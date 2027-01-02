// SPDX-License-Identifier: GPL-2.0-or-later
// k27 0248: the kernel's own ipc_service_port_derive_sblabel(). A program connects to a service: the security policies are asked once,
// for the channel to the service. When one refuses, the label derived for the new port is given back and the port is not made.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define CONFIG_MACF 1
#define XNU_TARGET_OS_OSX 1
#define MPO_FILTER_MSG 1
#define MPO_IMMOVABLE_RECEIVE 2
#define MACH_MSG_FILTER_CALLBACKS_VERSION_1 1
#define MACH_PORT_VALID(name) ((name) != 0)
#define __static_testable static
#define __mockable

enum { KERN_SUCCESS = 0, KERN_INVALID_NAME = 15, KERN_INVALID_CAPABILITY = 20, KERN_DENIED = 53 };
enum { IOT_PORT, IOT_SERVICE_PORT, IOT_CONNECTION_PORT };

typedef int kern_return_t;
typedef bool boolean_t;
typedef unsigned mach_port_name_t, mpo_flags_t;

struct service { void *ispl_sblabel; const char *name; };
typedef struct { int io_type; bool io_filtered; struct service *iol_service; void *iol_connection; } ipc_object_label_t;
typedef struct port { ipc_object_label_t label; int locked; } *ipc_port_t;
struct mach_service_port_info { char mspi_string_name[32]; uint8_t mspi_domain_type; };

static struct port port;
static int answer, asked, service_references, derived, given_back;
static bool filtering;
static char service_label, connection_label;

static void *current_space(void) { return NULL; }
static bool mach_msg_filter_at_least(int version) { return version == 1; }
static bool ip_is_any_service_port_type(int type) { return type == IOT_SERVICE_PORT; }
static ipc_object_label_t ip_label_get(ipc_port_t p) { assert(p->locked == 1); return p->label; }
static void ip_mq_unlock_label_put(ipc_port_t p, ipc_object_label_t *l) { (void)l; p->locked--; }

static kern_return_t
ipc_port_translate_send(void *space, mach_port_name_t name, ipc_port_t *p)
{
	(void)space;
	(void)name;
	port.locked++;
	*p = &port;
	return KERN_SUCCESS;
}

static void
ipc_service_port_label_get_info(struct service *s, struct mach_service_port_info *info)
{
	strcpy(info->mspi_string_name, s->name);
}

static void mach_msg_filter_retain_sblabel_callback(void *l) { assert(l == &service_label); service_references++; }

static void *
mach_msg_filter_derive_sblabel_from_service_port_callback(void *l, boolean_t *send_side)
{
	assert(l == &service_label && service_references-- == 1);
	*send_side = filtering;
	derived++;
	return &connection_label;
}

static void mach_msg_filter_dealloc_service_port_sblabel_callback(void *l) { assert(l == &connection_label); given_back++; }

static int
policy(struct mach_service_port_info *info)
{
	assert(port.locked == 0 && strcmp(info->mspi_string_name, "org.example.service") == 0);
	asked++;
	return answer;
}
#define mac_proc_check_service_port_derive policy
#define mac_proc_notify_service_port_derive policy

#include "service_port.h"

static ipc_object_label_t
connect_to(const char *name, void *label, unsigned flags, int refusal, kern_return_t expected)
{
	struct service service = { label, name };
	ipc_object_label_t made = { .io_type = IOT_CONNECTION_PORT };

	port = (struct port){ .label = { .io_type = IOT_SERVICE_PORT, .iol_service = &service } };
	answer = refusal;
	asked = derived = given_back = 0;
	assert(ipc_service_port_derive_sblabel(1, &made, flags) == expected);
	assert(port.locked == 0 && service_references == 0);
	return made;
}

int
main(void)
{
	static const char name[] = "org.example.service";
	ipc_object_label_t made;

	filtering = true;
	made = connect_to(name, &service_label, 0, 0, KERN_SUCCESS);
	assert(asked == 1 && derived == 1 && given_back == 0 && made.iol_connection == &connection_label && made.io_filtered);

	made = connect_to(name, &service_label, 0, 1, KERN_DENIED);
	assert(asked == 1 && derived == 1 && given_back == 1 && made.iol_connection == NULL);

	// a service without a sandbox label: nothing to give back
	made = connect_to(name, NULL, 0, 1, KERN_DENIED);
	assert(asked == 1 && derived == 0 && given_back == 0);

	// the channel back from the service, and a service without a name, are nobody's question
	made = connect_to(name, &service_label, MPO_IMMOVABLE_RECEIVE, 1, KERN_SUCCESS);
	assert(asked == 0 && derived == 0 && made.iol_connection == NULL);
	made = connect_to("", &service_label, 0, 1, KERN_SUCCESS);
	assert(asked == 0 && derived == 1 && given_back == 0);
	return 0;
}
