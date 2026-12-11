/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Host test of k27 0149 (patches/k27/0149-k27-piano-perflevel2-and-cpufamily.patch): hw.nperflevels and hw.perflevelN.*
 * report the SM8750's two Oryon clusters while the scheduler keeps k27 0100's one type P; hw.cpufamily on Oryon; and the
 * commpage's SME capability bits stay clear while the kernel keeps SME off.
 *
 * tooling/k27/test-piano-perflevel.py writes next to this file, then compiles it with and without the sanitizers:
 *   piano_perflevel_policy.h    the policy, as the patch adds it
 *   piano-machine-routines.inc  the per-die CPU count: from the patch, or with -DPIANO_TEST_FULL_HANDLER the staged
 *                               osfmk/arm64/machine_routines.c's real ml_cpu_up/down_update_counts and the count beside them
 *   piano-machine-common.inc    (full handler) the staged machine_routines_common.c's real ml_cpu_get_info_type,
 *                               ml_get_cpu_number_type, ml_cpu_cache_sharing, ml_get_cpu_types, ml_get_cluster_type_name
 *   piano-kern-mib.inc          the patch's added functions, or (full handler) the staged bsd/kern/kern_mib.c's real
 *                               cpu_type_for_perflevel ... sysctl_hw_cachesize, sysctl_hw_generic among them
 *   piano-cpuid.inc             the patch's piano_cpufamily(), or (full handler) the staged cpuid.c's real cpuid_get_cpufamily()
 *   piano-commpage.inc          (full handler) the staged commpage.c's real commpage_init_cpu_capabilities()
 *   piano-constants.inc         (full handler) the kernel header constants the real code names
 *   piano-mib-init.inc          (full handler) the staged kern_mib.c's lines that fill hw.cacheconfig
 *
 * The kernel API below is a model: the CPUs, the dies, the cache geometry k27 0126 decodes, the boot arguments. A
 * DEVELOPMENT kernel's assert stops the test, and so does cache_info_type() of a type no CPU filled (the kernel would
 * wait for it forever).
 */
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef PIANO_TEST_FULL_HANDLER
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "piano_perflevel_policy.h"

static unsigned checks;
#define CHECK(condition) do { ++checks; if (!(condition)) { \
	fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #condition); exit(1); } } while (0)

/* A DEVELOPMENT kernel stops on a failed assert: so does the test. */
#define assert(condition) do { if (!(condition)) { \
	fprintf(stderr, "kernel assert: %s (%s:%d)\n", #condition, __FILE__, __LINE__); abort(); } } while (0)

#ifndef __unused
#define __unused __attribute__((unused))
#endif
#ifndef __assert_only
#define __assert_only __attribute__((unused))
#endif

#define relaxed memory_order_relaxed
#define acquire memory_order_acquire
#define release memory_order_release
#define os_atomic_load(p, o) atomic_load_explicit((p), (o))
#define os_atomic_inc(p, o) ((void)atomic_fetch_add_explicit((p), 1, (o)))
#define os_atomic_dec(p, o) ((void)atomic_fetch_sub_explicit((p), 1, (o)))
#define os_atomic_store(p, v, o) atomic_store_explicit((p), (v), (o))

/* bsd/sys/sysctl.h:285 and bsd/kern/kern_mib.c:211, as the handler sees them. */
struct sysctl_req {
	int (*oldfunc)(struct sysctl_req *, const void *, size_t);
	void *data;
};
struct sysctl_oid;
#define SYSCTL_OUT(r, p, l) (r->oldfunc)(r, p, l)
#define SYSCTL_RETURN(r, x) SYSCTL_OUT(r, &x, sizeof(x))

static size_t
host_strlcpy(char *to, const char *from, size_t size)
{
	size_t length = strlen(from);
	if (size) {
		size_t n = length < size - 1 ? length : size - 1;
		memcpy(to, from, n);
		to[n] = 0;
	}
	return length;
}
#undef strlcpy
#undef bzero
#define strlcpy host_strlcpy
#define bzero(p, n) memset((p), 0, (n))

/* ---- what the handler sees of the kernel ---- */
typedef enum {
	CLUSTER_TYPE_INVALID = -1,
	CLUSTER_TYPE_SMP = 0,
	CLUSTER_TYPE_E = 1,
	CLUSTER_TYPE_P = 2,
	CLUSTER_TYPE_M = 3,
	MAX_CPU_TYPES,
} cluster_type_t;

#define HAS_MCORE 0                  /* BCM2837.h leaves it out: a P cluster is "Performance" */
#define APPLE_ARM64_ARCH_FAMILY 0
#define XNU_TARGET_OS_OSX 0
#define MODEL_MAX_CPUS 12             /* the model's: eight for the SM8750, room for a third die */
#define MAX_CPU_CLUSTERS 4

typedef struct {
	unsigned int cpu_id;
	uint32_t phys_id;
	unsigned int cluster_id;
	cluster_type_t cluster_type;
	unsigned int die_cluster_id;
} ml_topology_cpu_t;

typedef struct {
	unsigned int cluster_id;
	cluster_type_t cluster_type;
	unsigned int num_cpus;
	unsigned int first_cpu_id;
	unsigned int die_cluster_id;
} ml_topology_cluster_t;

typedef struct {
	unsigned int num_cpus;
	unsigned int max_cpu_id;
	unsigned int num_clusters;
	ml_topology_cpu_t *cpus;
	ml_topology_cluster_t *clusters;
	ml_topology_cpu_t *boot_cpu;
	unsigned int cluster_types;
	unsigned int cluster_type_num_cpus[MAX_CPU_TYPES];
} ml_topology_info_t;

struct ml_cpu_info {
	unsigned long vector_unit;
	unsigned long cache_line_size;
	unsigned long l1_icache_size;
	unsigned long l1_dcache_size;
	unsigned long l2_settings;
	unsigned long l2_cache_size;
	unsigned long l3_settings;
	unsigned long l3_cache_size;
};
typedef struct ml_cpu_info ml_cpu_info_t;

typedef struct {
	bool c_valid;
	unsigned long c_linesz;
	unsigned long c_isize;
	unsigned long c_dsize;
	unsigned long c_l2size;
} cache_info_t;

/* The SM8750 as k27 0126 decodes it (the Step 3.6.15 readings): 64 B lines, 128 KiB L1I, 64 KiB L1D, 12 MiB L2 a cluster. */
static const unsigned long kPrimeL1I = 131072, kPrimeL1D = 65536, kL2 = 12582912, kLine = 64;
/* The ADT-native E cluster of the model is given other numbers, so that a wrong type answering is visible. */
static const unsigned long kModelEL2 = 4194304;

static cache_info_t model_cache[MAX_CPU_TYPES];
static _Atomic unsigned int cluster_type_num_active_cpus[MAX_CPU_TYPES];
static _Atomic unsigned int piano_die_active_cpus[PIANO_PERFLEVELS];
static ml_topology_cpu_t model_cpus[MODEL_MAX_CPUS];
static ml_topology_cluster_t model_clusters[MAX_CPU_CLUSTERS];
static ml_topology_info_t model_topology;
static bool piano_oryon_topology;              /* k27 0100 */
static int arg_perflevels_found, arg_perflevels = 1;
static int arg_cpufamily_found, arg_cpufamily;
static unsigned calls_get_info, calls_get_info_type[MAX_CPU_TYPES];
static uint64_t cacheconfig[10] __unused;
static int packages __unused;

static bool
PE_parse_boot_argn(const char *name, void *value, int size)
{
	int found, number;

	if (strcmp(name, "piano-oryon-perflevels") == 0) {
		found = arg_perflevels_found;
		number = arg_perflevels;
	} else if (strcmp(name, "piano-cpufamily") == 0) {
		found = arg_cpufamily_found;
		number = arg_cpufamily;
	} else {
		fprintf(stderr, "boot argument not modelled: %s\n", name);
		abort();
	}
	if (!found) {
		return false;
	}
	CHECK(size == 4);                           /* an int, as the readers ask for */
	*(int32_t *)value = number;
	return true;
}

static cache_info_t *
cache_info_type(cluster_type_t type)
{
	/* The kernel waits for the first CPU of the type to fill it: here that wait has no end. */
	if (!model_cache[type].c_valid) {
		fprintf(stderr, "cache_info_type(%d): no CPU of that type filled it\n", (int)type);
		abort();
	}
	calls_get_info_type[type]++;                /* every read of a type's geometry comes through here */
	return &model_cache[type];
}

static const ml_topology_info_t *
ml_get_topology_info(void)
{
	return &model_topology;
}

void ml_cpu_get_info_type(ml_cpu_info_t *info, cluster_type_t type);

/* The tree's ml_cpu_get_info is this one line (the boot CPU's type); it stays here so that its calls are counted. */
static void __unused
ml_cpu_get_info(ml_cpu_info_t *info)
{
	calls_get_info++;
	ml_cpu_get_info_type(info, model_topology.boot_cpu->cluster_type);
}

#ifdef PIANO_TEST_FULL_HANDLER
/* The staged text is arm64 kernel code whatever the host is. */
#ifndef __arm64__
#define __arm64__ 1
#endif
#ifndef __ARM_ARCH__
#define __ARM_ARCH__ 8
#endif

/* osfmk/kern/bits.h, as ml_cpu_cache_sharing uses it. */
#define BIT(b) (1ULL << (b))
static bool
bit_test(uint64_t mask, unsigned int bit)
{
	return (mask & BIT(bit)) != 0;
}
#define bit_set(mask, b) ((mask) |= BIT(b))

/* the tree's own ml_cpu_get_info_type, ml_get_cpu_number_type, ml_cpu_cache_sharing, ml_get_cpu_types,
 * ml_get_cluster_type_name and its names, from the staged osfmk/arm/machine_routines_common.c */
#include "piano-machine-common.inc"
#else
/* The same five, as the model of them for the patch's own code. */
static unsigned int __unused
ml_get_cpu_types(void)
{
	return model_topology.cluster_types;
}

void
ml_cpu_get_info_type(ml_cpu_info_t *info, cluster_type_t type)
{
	cache_info_t *c = cache_info_type(type);

	info->vector_unit = 0;
	info->cache_line_size = c->c_linesz;
	info->l1_icache_size = c->c_isize;
	info->l1_dcache_size = c->c_dsize;
	info->l2_settings = 1;
	info->l2_cache_size = c->c_l2size;
	info->l3_settings = 0;
	info->l3_cache_size = 0xFFFFFFFF;
}

static unsigned int __unused
ml_get_cpu_number_type(cluster_type_t type, bool logical __unused, bool available)
{
	return available ? atomic_load(&cluster_type_num_active_cpus[type]) :
	       model_topology.cluster_type_num_cpus[type];
}

/* The kernel counts the CPUs of the first cluster of the type, then stops: its wanted set holds that one type. */
static unsigned int
ml_cpu_cache_sharing(unsigned int level, cluster_type_t type, bool include_all __unused)
{
	if (level == 0) {
		return model_topology.num_cpus;
	}
	if (level > 2) {
		return 0;
	}
	if (level == 1) {
		return 1;
	}
	unsigned int cpus = 0;
	for (unsigned int i = 0; i < model_topology.num_clusters; i++) {
		const ml_topology_cluster_t *cluster = &model_topology.clusters[i];
		if (cluster->cluster_type == type) {
			for (unsigned int j = cluster->first_cpu_id; j < cluster->first_cpu_id + cluster->num_cpus; j++) {
				if (model_topology.cpus[j].cluster_type == type) {
					cpus++;
				}
			}
			break;
		}
	}
	return cpus;
}

/* osfmk/arm/machine_routines_common.c cluster_type_names, BCM2837 (no M core). */
static const char *const cluster_type_names[MAX_CPU_TYPES] = {
	[CLUSTER_TYPE_SMP] = "Standard",
	[CLUSTER_TYPE_E] = "Efficiency",
	[CLUSTER_TYPE_P] = "Performance",
};

static void
ml_get_cluster_type_name(cluster_type_t type, char *name, size_t size)
{
	strlcpy(name, cluster_type_names[type], size);
}
#endif /* !PIANO_TEST_FULL_HANDLER */

/* ---- the OIDs: bsd/kern/kern_mib.c's and bsd/sys/sysctl.h's (the full handler takes them from the staged files) ---- */
#ifdef PIANO_TEST_FULL_HANDLER
#include "piano-constants.inc"
#else
#define CTLHW_RETQUAD   (1U << 31)
#define CTLHW_LOCAL     (1U << 30)
#define CTLHW_PERFLEVEL (1U << 29)
#define HW_PERFLEVEL_PHYSICALCPU      (11 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_PHYSICALCPUMAX   (12 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_LOGICALCPU       (13 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_LOGICALCPUMAX    (14 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_L1ICACHESIZE     (15 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_L1DCACHESIZE     (16 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_L2CACHESIZE      (17 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_CPUSPERL2        (18 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_L3CACHESIZE      (19 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_CPUSPERL3        (20 | CTLHW_PERFLEVEL)
#define HW_PERFLEVEL_NAME             (21 | CTLHW_PERFLEVEL)
#endif /* !PIANO_TEST_FULL_HANDLER */

static const struct {
	const char *name;
	unsigned int arg2;
} level_oids[] = {
	{ "physicalcpu", HW_PERFLEVEL_PHYSICALCPU },
	{ "physicalcpu_max", HW_PERFLEVEL_PHYSICALCPUMAX },
	{ "logicalcpu", HW_PERFLEVEL_LOGICALCPU },
	{ "logicalcpu_max", HW_PERFLEVEL_LOGICALCPUMAX },
	{ "l1icachesize", HW_PERFLEVEL_L1ICACHESIZE },
	{ "l1dcachesize", HW_PERFLEVEL_L1DCACHESIZE },
	{ "l2cachesize", HW_PERFLEVEL_L2CACHESIZE },
	{ "cpusperl2", HW_PERFLEVEL_CPUSPERL2 },
	{ "l3cachesize", HW_PERFLEVEL_L3CACHESIZE },
	{ "cpusperl3", HW_PERFLEVEL_CPUSPERL3 },
	{ "name", HW_PERFLEVEL_NAME },
};

/* MIDR, as osfmk/arm/cpuid.h lays it out: the family reader keys on the implementor. */
typedef struct {
	uint32_t arm_rev : 4, arm_part : 12, arm_arch : 4, arm_variant : 4, arm_implementor : 8;
} arm_cpuid_bits_t;
typedef union {
	arm_cpuid_bits_t arm_info;
	uint32_t value;
} arm_cpu_info_t;
static arm_cpu_info_t model_cpuid;
static arm_cpu_info_t *
cpuid_info(void)
{
	return &model_cpuid;
}

/* ---- what else the staged tree's real code names ---- */
#ifdef PIANO_TEST_FULL_HANDLER
/* the policy's constants against the staged tree's */
_Static_assert(PIANO_CPUFAMILY_DEFAULT == CPUFAMILY_ARM_BLIZZARD_AVALANCHE, "the default family is the M2's");
_Static_assert(PIANO_CPU_VID_QUALCOMM == 0x51, "Oryon's MIDR implementor");

#define CPU_TYPE_ARM64 12
#define CPU_SUBTYPE_ARM64_ALL 0
typedef int kern_return_t;
typedef int host_t;
typedef unsigned int mach_msg_type_number_t;
#define KERN_SUCCESS 0
#define HOST_BASIC_INFO 1
#define HOST_BASIC_INFO_COUNT 5
typedef struct {
	int max_cpus, avail_cpus, physical_cpu, physical_cpu_max, logical_cpu, logical_cpu_max, cpu_type, cpu_subtype;
} host_basic_info_data_t;
typedef host_basic_info_data_t *host_info_t;

static kern_return_t host_info_status = KERN_SUCCESS;
static kern_return_t
host_info(host_t host __unused, int flavor __unused, host_info_t info, mach_msg_type_number_t *count __unused)
{
	if (host_info_status != KERN_SUCCESS) {
		return host_info_status;
	}
	info->max_cpus = 8;
	info->avail_cpus = 8;
	info->physical_cpu = 8;
	info->physical_cpu_max = 8;
	info->logical_cpu = 8;
	info->logical_cpu_max = 8;
	info->cpu_type = CPU_TYPE_ARM64;
	info->cpu_subtype = CPU_SUBTYPE_ARM64_ALL;
	return KERN_SUCCESS;
}

typedef void *vm_map_t;
static unsigned long page_size = 4096, max_mem = 16ul << 30, vm_page_wire_count = 1000;
#define current_task() ((void *)0)
#define get_task_map(task) ((vm_map_t)(task))
static unsigned long
vm_map_page_size(vm_map_t map __unused)
{
	return page_size;
}
static bool
PEGetTargetName(char *name, unsigned int size __unused)
{
	strcpy(name, "piano-target");
	return true;
}
static bool
PEGetProductName(char *name, unsigned int size __unused)
{
	strcpy(name, "piano-product");
	return true;
}
static bool
PEGetMachineName(char *name, unsigned int size __unused)
{
	strcpy(name, "piano-machine");
	return true;
}
static bool
PEGetModelName(char *name, unsigned int size __unused)
{
	strcpy(name, "piano-model");
	return true;
}
static int
PEGetPlatformEpoch(void)
{
	return 3;
}
static unsigned long
ml_get_machine_mem(void)
{
	return max_mem;
}
static unsigned int
ml_wait_max_cpus(void)
{
	return model_topology.max_cpu_id + 1;
}

/* the commpage: its words, its feature decoder, the kernel's SME version */
static uint8_t commpage_rw[0x200];
#define _COMM_PAGE_RW_OFFSET 0
#define _COMM_PAGE_CPU_CAPABILITIES ((uintptr_t)commpage_rw + 0x08)
#define _COMM_PAGE_CPU_CAPABILITIES64 ((uintptr_t)commpage_rw + 0x10)
#define SECURITY_READ_ONLY_LATE(type) static type
SECURITY_READ_ONLY_LATE(uint64_t) _cpu_capabilities = 0;
#define HAS_UCNORMAL_MEM 0
static int gUCNormalMem __unused;      /* read by its sysctl when HAS_UCNORMAL_MEM */
static int gARM_FEAT_SME, gARM_FEAT_SME2, gARM_FEAT_SME2p1;

typedef enum {
	ARM_SME_UNSUPPORTED = 0,
	ARM_FEAT_SME,
	ARM_FEAT_SME2,
	ARM_FEAT_SME2p1,
	ARM_SME_VERSION_MAX,
} arm_sme_version_t;
static arm_sme_version_t model_sme_version;
static arm_sme_version_t __unused
arm_sme_version(void)
{
	return model_sme_version;
}
static bool decoder_advertises_sme;     /* a decoder that sets the SME bits whatever the kernel enables */
static void
commpage_init_arm_optional_features(uint64_t *bits)
{
	/* commpage.c's pfr1 decoder: one bit per SME version the kernel enabled ... */
	if (model_sme_version >= ARM_FEAT_SME) {
		*bits |= kHasFeatSME;
	}
	if (model_sme_version >= ARM_FEAT_SME2) {
		*bits |= kHasFeatSME2;
	}
	if (model_sme_version >= ARM_FEAT_SME2p1) {
		*bits |= kHasFeatSME2p1;
	}
	/* ... and what this model adds: the bits without the kernel's SME. */
	if (decoder_advertises_sme) {
		*bits |= kHasFeatSME | kHasFeatSME2 | kHasFeatSME2p1;
	}
}
static int
commpage_cpus(void)
{
	return 8;
}
#endif /* PIANO_TEST_FULL_HANDLER */

static struct {
	_Atomic unsigned int physical_cpu;
	_Atomic unsigned int logical_cpu;
} machine_info __unused;

/* ---- the code under test ---- */
#include "piano-machine-routines.inc"
#include "piano-cpuid.inc"
#include "piano-kern-mib.inc"
#ifdef PIANO_TEST_FULL_HANDLER
#include "piano-commpage.inc"
static void
model_sysctl_mib_init_arm64(void)
{
#include "piano-mib-init.inc"
}
#endif

/* ---- asking the handler ---- */
struct answer {
	int error;
	size_t size;
	union {
		int32_t i;
		int64_t q;
		uint64_t quads[10];
		char s[96];
	} v;
};

static int
answer_oldfunc(struct sysctl_req *req, const void *ptr, size_t size)
{
	struct answer *a = req->data;
	if (size > sizeof(a->v)) {
		abort();
	}
	memcpy(&a->v, ptr, size);
	a->size = size;
	return 0;
}

/*
 * One OID of the handler. The OIDs outside hw.perflevelN.* carry no level (-1). The counters say which
 * cache the answer was read from: the boot CPU's (calls_get_info) or a type's (calls_get_info_type).
 */
static struct answer
ask(int level, unsigned int arg2)
{
	struct answer a;
	struct sysctl_req req;

	memset(&a, 0, sizeof(a));
	req.oldfunc = answer_oldfunc;
	req.data = &a;
	calls_get_info = 0;
	memset(calls_get_info_type, 0, sizeof(calls_get_info_type));
#ifdef PIANO_TEST_FULL_HANDLER
	a.error = sysctl_hw_generic(NULL, (void *)(intptr_t)level, (int)arg2, &req);
#else
	a.error = sysctl_hw_piano_level(&req, level, (int)arg2);
#endif
	return a;
}

static int32_t
answer_int(struct answer a, unsigned int arg2, int line)
{
	if (a.error != 0 || a.size != sizeof(int32_t)) {
		fprintf(stderr, "line %d: oid 0x%x: error %d, %zu bytes\n", line, arg2, a.error, a.size);
		exit(1);
	}
	return a.v.i;
}

static int64_t
answer_quad(struct answer a, unsigned int arg2, int line)
{
	if (a.error != 0 || a.size != sizeof(int64_t)) {
		fprintf(stderr, "line %d: oid 0x%x: error %d, %zu bytes\n", line, arg2, a.error, a.size);
		exit(1);
	}
	return a.v.q;
}

#define ASK_INT(level, arg2) answer_int(ask(level, arg2), (arg2), __LINE__)
#define ASK_QUAD(level, arg2) answer_quad(ask(level, arg2), (arg2), __LINE__)

/* ---- the model ---- */
static void
reset_model(void)
{
	memset(model_cache, 0, sizeof(model_cache));
	model_cache[CLUSTER_TYPE_P] = (cache_info_t){ true, kLine, kPrimeL1I, kPrimeL1D, kL2 };
	model_cache[CLUSTER_TYPE_E] = (cache_info_t){ true, kLine, kPrimeL1I, kPrimeL1D, kModelEL2 };
	memset(cluster_type_num_active_cpus, 0, sizeof(cluster_type_num_active_cpus));
	memset(&piano_die_active_cpus, 0, sizeof(piano_die_active_cpus));
	memset(&machine_info, 0, sizeof(machine_info));
	calls_get_info = 0;
	memset(calls_get_info_type, 0, sizeof(calls_get_info_type));
	piano_oryon_topology = true;
	arg_perflevels_found = 0;
	arg_perflevels = 1;
	arg_cpufamily_found = 0;
	arg_cpufamily = 0;
	model_cpuid.value = 0x510f0010;             /* Oryon v2: implementor 0x51, as k27 0148 reports it */
}

/* Oryon CPUs: die cluster 0 (perf CPUs) and die cluster 1 (prime CPUs); a third die can be added. With
 * k27 0100 off the ADT's types stand: E in die cluster 0, P in die cluster 1. */
static void
build_topology(unsigned int perf, unsigned int prime, unsigned int other_die, bool oryon)
{
	unsigned int n = 0;

	memset(&model_topology, 0, sizeof(model_topology));
	memset(model_cpus, 0, sizeof(model_cpus));
	memset(model_clusters, 0, sizeof(model_clusters));
	const unsigned int counts[] = { perf, prime, other_die };
	for (unsigned int die = 0; die < sizeof(counts) / sizeof(counts[0]); die++) {
		if (counts[die] == 0 || n + counts[die] > MODEL_MAX_CPUS) {
			continue;
		}
		cluster_type_t type = oryon || die != 0 ? CLUSTER_TYPE_P : CLUSTER_TYPE_E;
		ml_topology_cluster_t *cluster = &model_clusters[model_topology.num_clusters++];
		cluster->cluster_id = model_topology.num_clusters - 1;
		cluster->cluster_type = type;
		cluster->num_cpus = counts[die];
		cluster->first_cpu_id = n;
		cluster->die_cluster_id = die;
		for (unsigned int i = 0; i < counts[die]; i++, n++) {
			model_cpus[n].cpu_id = n;
			model_cpus[n].phys_id = (die << 16) | (i << 8);
			model_cpus[n].cluster_id = cluster->cluster_id;
			model_cpus[n].cluster_type = type;
			model_cpus[n].die_cluster_id = die;
		}
		model_topology.cluster_type_num_cpus[type] += counts[die];
		model_topology.cluster_types |= 1u << type;
	}
	model_topology.num_cpus = n;
	model_topology.max_cpu_id = n - 1;
	model_topology.cpus = model_cpus;
	model_topology.clusters = model_clusters;
	model_topology.boot_cpu = &model_cpus[0];
}

/* What cpu_up()/cpu_down() run: the kernel's two counters, or (patch mode) the patch's beside the type's. */
static void
cpu_up(unsigned int cpu_id)
{
#ifdef PIANO_TEST_FULL_HANDLER
	ml_cpu_up_update_counts((int)cpu_id);
#else
	atomic_fetch_add(&cluster_type_num_active_cpus[model_cpus[cpu_id].cluster_type], 1);
	piano_die_count_cpu(&model_cpus[cpu_id], true);
#endif
}

static void
cpu_down(unsigned int cpu_id)
{
#ifdef PIANO_TEST_FULL_HANDLER
	ml_cpu_down_update_counts((int)cpu_id);
#else
	atomic_fetch_sub(&cluster_type_num_active_cpus[model_cpus[cpu_id].cluster_type], 1);
	piano_die_count_cpu(&model_cpus[cpu_id], false);
#endif
}

#ifdef PIANO_TEST_FULL_HANDLER

/* What a faked level count does on a DEVELOPMENT kernel: the kernel has one type, so level 1 has none. */
static void
ask_for_level_one(void)
{
	cpu_type_for_perflevel(1);
}

static bool
child_stops(void (*call)(void))
{
	pid_t pid = fork();
	if (pid == 0) {
		freopen("/dev/null", "w", stderr);
		call();
		_exit(0);
	}
	int status = 0;
	if (waitpid(pid, &status, 0) != pid) {
		abort();
	}
	return WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
}
#endif

/* The topology's CPUs brought up, on empty counters. */
static void
start_cpus(void)
{
	memset(cluster_type_num_active_cpus, 0, sizeof(cluster_type_num_active_cpus));
	memset(&piano_die_active_cpus, 0, sizeof(piano_die_active_cpus));
	memset(&machine_info, 0, sizeof(machine_info));
	for (unsigned int i = 0; i < model_topology.num_cpus; i++) {
		cpu_up(i);
	}
}

/* ---- checks ---- */
static void
check_level_absent(int level)
{
	for (size_t i = 0; i < sizeof(level_oids) / sizeof(level_oids[0]); i++) {
		struct answer a = ask(level, level_oids[i].arg2);
		if (a.error != ENOENT || a.size != 0) {
			fprintf(stderr, "level %d, %s: error %d, %zu bytes\n", level, level_oids[i].name, a.error, a.size);
			exit(1);
		}
	}
	checks += sizeof(level_oids) / sizeof(level_oids[0]);
}

/*
 * A level answered with type P's cache geometry and the stock name of P or E: `up` CPUs up, `total` in all and
 * `per_l2` sharing an L2 (a die cluster's, or the type's first cluster when one level is reported).
 */
static void
check_level(int level, unsigned int up, int32_t total, int32_t per_l2, const char *name)
{
	const int32_t all = total;

	CHECK(ASK_INT(level, HW_PERFLEVEL_PHYSICALCPU) == (int32_t)up);
	CHECK(ASK_INT(level, HW_PERFLEVEL_LOGICALCPU) == (int32_t)up);
	CHECK(ASK_INT(level, HW_PERFLEVEL_PHYSICALCPUMAX) == all);
	CHECK(ASK_INT(level, HW_PERFLEVEL_LOGICALCPUMAX) == all);
	ASK_INT(level, HW_PERFLEVEL_L1ICACHESIZE);
	CHECK(calls_get_info == 0 && calls_get_info_type[CLUSTER_TYPE_P] == 1);
	CHECK(ASK_INT(level, HW_PERFLEVEL_L1ICACHESIZE) == (int32_t)kPrimeL1I);
	CHECK(ASK_INT(level, HW_PERFLEVEL_L1DCACHESIZE) == (int32_t)kPrimeL1D);
	CHECK(ASK_INT(level, HW_PERFLEVEL_L2CACHESIZE) == (int32_t)kL2);
	CHECK(ASK_QUAD(level, HW_PERFLEVEL_L2CACHESIZE | CTLHW_RETQUAD) == (int64_t)kL2);
	CHECK(ASK_INT(level, HW_PERFLEVEL_CPUSPERL2) == per_l2);
	CHECK(ask(level, HW_PERFLEVEL_L3CACHESIZE).error == EINVAL);
	CHECK(ask(level, HW_PERFLEVEL_CPUSPERL3).error == EINVAL);

	struct answer a = ask(level, HW_PERFLEVEL_NAME);
	if (a.error != 0 || strcmp(a.v.s, name) != 0) {
		fprintf(stderr, "level %d's name: error %d, \"%s\"\n", level, a.error, a.v.s);
		exit(1);
	}
	++checks;
}

static bool
family_of_this_patch(uint32_t *family)
{
#ifdef PIANO_TEST_FULL_HANDLER
	*family = (uint32_t)cpuid_get_cpufamily();
	return true;
#else
	int value = 0;
	if (!piano_cpufamily(&value)) {
		return false;                           /* the stock switch answers this CPU */
	}
	*family = (uint32_t)value;
	return true;
#endif
}

/* hw.cpufamily on Oryon: the default without the argument, the argument's value with it (0 is CPUFAMILY_UNKNOWN). */
static void
check_cpufamily(void)
{
	static const uint32_t families[] = { 0, 0xda33d83du, 0x1b588bb3u, 0x8765edeau, 0xfa33415eu, 0x6f5129acu, 0xffffffffu, 1u };
	uint32_t family = 0;

	CHECK(family_of_this_patch(&family) && family == 0xda33d83du);
#ifdef PIANO_TEST_FULL_HANDLER
	CHECK((uint32_t)ASK_INT(-1, HW_LOCAL_CPUFAMILY) == 0xda33d83du);
#endif
	arg_cpufamily_found = 1;
	for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
		arg_cpufamily = (int32_t)families[i];
		CHECK(family_of_this_patch(&family) && family == families[i]);
#ifdef PIANO_TEST_FULL_HANDLER
		CHECK((uint32_t)ASK_INT(-1, HW_LOCAL_CPUFAMILY) == families[i]);
#endif
	}

	model_cpuid.arm_info.arm_implementor = 0x41;
#ifdef PIANO_TEST_FULL_HANDLER
	/* Another implementor keeps the stock switch, and the argument is not read: an ARM core, an Apple one, Intel. */
	model_cpuid.arm_info.arm_part = CPU_PART_CORTEXA7;
	CHECK(family_of_this_patch(&family) && family == CPUFAMILY_ARM_15);
	CHECK((uint32_t)ASK_INT(-1, HW_LOCAL_CPUFAMILY) == CPUFAMILY_ARM_15);
	model_cpuid.arm_info.arm_implementor = CPU_VID_APPLE;
	model_cpuid.arm_info.arm_part = CPU_PART_AVALANCHE_ELLIS;
	CHECK(family_of_this_patch(&family) && family == CPUFAMILY_ARM_BLIZZARD_AVALANCHE);
	model_cpuid.arm_info.arm_implementor = CPU_VID_INTEL;
	CHECK(family_of_this_patch(&family) && family == CPUFAMILY_ARM_XSCALE);
	CHECK(ASK_INT(-1, HW_LOCAL_CPUSUBFAMILY) == 0);
	model_cpuid.arm_info.arm_implementor = PIANO_CPU_VID_QUALCOMM;
	model_cpuid.arm_info.arm_part = 0xfff;
	arg_cpufamily = (int32_t)0x8765edeau;
	CHECK(family_of_this_patch(&family) && family == 0x8765edeau);
#else
	CHECK(!family_of_this_patch(&family));
	model_cpuid.arm_info.arm_implementor = PIANO_CPU_VID_QUALCOMM + 1;
	CHECK(!family_of_this_patch(&family));
#endif
	model_cpuid.value = 0x510f0010;
	arg_cpufamily_found = 0;
}

/* The policy: each SME bit and its flag survive only the SME version the kernel enabled; nothing else moves. */
static void
check_sme_policy(void)
{
	const uint64_t all = PIANO_KHASFEAT_SME | PIANO_KHASFEAT_SME2 | PIANO_KHASFEAT_SME2P1;
	const uint64_t words[] = { 0, PIANO_KHASFEAT_SME, PIANO_KHASFEAT_SME2, PIANO_KHASFEAT_SME2P1, all,
		~(uint64_t)0, 0x0000ffffffffffffull, all | 0x0000ff00ull };

	/* the commpage ABI: cpu_capabilities.h's bits */
	CHECK(PIANO_KHASFEAT_SME == 0x0800000000000000ull);
	CHECK(PIANO_KHASFEAT_SME2 == 0x1000000000000000ull);
	CHECK(PIANO_KHASFEAT_SME2P1 == 0x2000000000000000ull);
	for (unsigned int version = 0; version <= 3; version++) {
		const uint64_t enabled = (version >= 1 ? PIANO_KHASFEAT_SME : 0) |
		    (version >= 2 ? PIANO_KHASFEAT_SME2 : 0) | (version >= 3 ? PIANO_KHASFEAT_SME2P1 : 0);
		for (size_t i = 0; i < sizeof(words) / sizeof(words[0]); i++) {
			const uint64_t out = piano_sme_capabilities(words[i], version);
			CHECK((out & all) == (words[i] & enabled));
			CHECK((out & ~all) == (words[i] & ~all));
			int sme = 1, sme2 = 1, sme2p1 = 1;
			piano_sme_flags(out, &sme, &sme2, &sme2p1);
			CHECK(sme == ((out & PIANO_KHASFEAT_SME) ? 1 : 0));
			CHECK(sme2 == ((out & PIANO_KHASFEAT_SME2) ? 1 : 0));
			CHECK(sme2p1 == ((out & PIANO_KHASFEAT_SME2P1) ? 1 : 0));
		}
	}
}

#ifdef PIANO_TEST_FULL_HANDLER
/*
 * The OIDs outside hw.perflevelN.* and the two sysctls that were not to change: hw.nperflevels answers
 * `nperflevels`; every cache OID reads `lowest`, the type of the kernel's own last level; hw.cachelinesize is the
 * boot CPU's line when `line_from_boot`, else the type's; hw.cacheconfig and hw.cachesize keep their course.
 */
static void
check_oids_outside_the_levels(int nperflevels, cluster_type_t lowest, bool line_from_boot)
{
	const cache_info_t *cache = &model_cache[lowest];

	CHECK(ASK_INT(-1, HW_NPERFLEVELS) == nperflevels);

	CHECK(ASK_INT(-1, HW_CACHELINE) == (int32_t)kLine);
	CHECK(calls_get_info == (line_from_boot ? 1u : 0u) && calls_get_info_type[lowest] == 1);
	CHECK(ASK_QUAD(-1, HW_CACHELINE | CTLHW_RETQUAD) == (int64_t)kLine);
	CHECK(calls_get_info == (line_from_boot ? 1u : 0u) && calls_get_info_type[lowest] == 1);
	CHECK(ASK_INT(-1, HW_L1ICACHESIZE) == (int32_t)cache->c_isize);
	CHECK(ASK_INT(-1, HW_L1DCACHESIZE) == (int32_t)cache->c_dsize);
	CHECK(ASK_INT(-1, HW_L2CACHESIZE) == (int32_t)cache->c_l2size);
	CHECK(ASK_QUAD(-1, HW_L2CACHESIZE | CTLHW_RETQUAD) == (int64_t)cache->c_l2size);
	CHECK(ask(-1, HW_L3CACHESIZE).error == EINVAL);
	CHECK(ASK_INT(-1, HW_VECTORUNIT) == 0);
	CHECK(ASK_QUAD(-1, HW_L2SETTINGS) == 1);       /* stock: the unsigned long itself */
	CHECK(ask(-1, HW_L3SETTINGS).error == EINVAL);

	CHECK(ASK_INT(-1, HW_NCPU) == 8);
	CHECK(ASK_INT(-1, HW_AVAILCPU) == 8);
	CHECK(ASK_INT(-1, HW_LOCAL_PHYSICALCPU) == 8);
	CHECK(ASK_INT(-1, HW_LOCAL_PHYSICALCPUMAX) == 8);
	CHECK(ASK_INT(-1, HW_LOCAL_LOGICALCPU) == 8);
	CHECK(ASK_INT(-1, HW_LOCAL_LOGICALCPUMAX) == 8);
	CHECK(ASK_INT(-1, HW_LOCAL_CPUTYPE) == CPU_TYPE_ARM64);
	CHECK(ASK_INT(-1, HW_LOCAL_CPUSUBTYPE) == CPU_SUBTYPE_ARM64_ALL);
	CHECK(ASK_INT(-1, HW_PAGESIZE) == 4096);
	CHECK(ASK_QUAD(-1, HW_PAGESIZE | CTLHW_RETQUAD) == 4096);
	CHECK(ASK_INT(-1, HW_USERMEM) == (int32_t)(max_mem - vm_page_wire_count * page_size));
	CHECK(ASK_INT(-1, HW_EPOCH) == 3);
	const struct {
		unsigned int arg2;
		const char *text;
	} strings[] = {
		{ HW_TARGET, "piano-target" }, { HW_PRODUCT, "piano-product" },
		{ HW_MACHINE, "piano-machine" }, { HW_MODEL, "piano-model" },
	};
	for (size_t i = 0; i < sizeof(strings) / sizeof(strings[0]); i++) {
		struct answer a = ask(-1, strings[i].arg2);
		CHECK(a.error == 0 && strcmp(a.v.s, strings[i].text) == 0);
	}
	CHECK(ask(-1, HW_LOCAL_CPUTHREADTYPE).error == ENOTSUP);
	CHECK(ask(-1, 0x1fffu).error == ENOTSUP);
	host_info_status = 5;
	CHECK(ask(-1, HW_NCPU).error == EINVAL);
	host_info_status = KERN_SUCCESS;

	/* hw.cacheconfig (the staged lines that fill it) and hw.cachesize */
	memset(cacheconfig, 0, sizeof(cacheconfig));
	model_sysctl_mib_init_arm64();
	CHECK(cacheconfig[0] == 8 && cacheconfig[1] == 1 && cacheconfig[2] == ml_cpu_cache_sharing(2, lowest, true));
	for (unsigned int i = 3; i < 10; i++) {
		CHECK(cacheconfig[i] == 0);
	}
	struct answer a;
	struct sysctl_req req;
	memset(&a, 0, sizeof(a));
	req.oldfunc = answer_oldfunc;
	req.data = &a;
	CHECK(sysctl_hw_cachesize(NULL, NULL, 0, &req) == 0 && a.size == 10 * sizeof(uint64_t));
	CHECK(a.v.quads[0] == max_mem && a.v.quads[1] == cache->c_dsize && a.v.quads[2] == cache->c_l2size);
	for (unsigned int i = 3; i < 10; i++) {
		CHECK(a.v.quads[i] == 0);
	}
}

/*
 * The commpage's capability word through the real commpage_init_cpu_capabilities(): for every SME version the kernel
 * may have, a decoder that advertises the bits without it, and every reported family, the three SME bits are those of
 * the kernel's SME version and the hw.optional.arm.FEAT_SME* flags follow them.
 */
static void
check_commpage_sme_bits(void)
{
	const uint64_t all = kHasFeatSME | kHasFeatSME2 | kHasFeatSME2p1;
	static const uint32_t families[] = { 0, 0xda33d83du, 0x1b588bb3u, 0x8765edeau, 0xfa33415eu, 0x6f5129acu };
	const uintptr_t word = _COMM_PAGE_CPU_CAPABILITIES64 + _COMM_PAGE_RW_OFFSET;
	const uintptr_t legacy = _COMM_PAGE_CPU_CAPABILITIES + _COMM_PAGE_RW_OFFSET;

	for (unsigned int version = 0; version <= 3; version++) {
		model_sme_version = (arm_sme_version_t)version;
		const uint64_t enabled = (version >= 1 ? kHasFeatSME : 0) |
		    (version >= 2 ? kHasFeatSME2 : 0) | (version >= 3 ? kHasFeatSME2p1 : 0);
		for (unsigned int advertises = 0; advertises < 2; advertises++) {
			decoder_advertises_sme = advertises != 0;
			for (size_t i = 0; i < sizeof(families) / sizeof(families[0]); i++) {
				arg_cpufamily = (int32_t)families[i];
				arg_cpufamily_found = families[i] != 0xda33d83du;
				gARM_FEAT_SME = gARM_FEAT_SME2 = gARM_FEAT_SME2p1 = 1;
				memset(commpage_rw, 0, sizeof(commpage_rw));
				commpage_init_cpu_capabilities();
				CHECK((uint32_t)cpuid_get_cpufamily() == families[i]);
				CHECK((_cpu_capabilities & all) == enabled);
				CHECK((*((uint64_t *)word) & all) == enabled);
				CHECK((*((uint32_t *)legacy) & all) == (uint32_t)enabled);
				CHECK(*((uint64_t *)word) == _cpu_capabilities);
				CHECK((_cpu_capabilities & kCache64) && (_cpu_capabilities & kHasVfp) &&
				    (_cpu_capabilities & kHasFMA) && (_cpu_capabilities & kFastThreadLocalStorage));
				CHECK(((_cpu_capabilities & kNumCPUs) >> kNumCPUsShift) == 8);
				CHECK(gARM_FEAT_SME == (version >= 1) && gARM_FEAT_SME2 == (version >= 2) &&
				    gARM_FEAT_SME2p1 == (version >= 3));
			}
		}
	}
	decoder_advertises_sme = false;
	arg_cpufamily_found = 0;
}
#endif /* PIANO_TEST_FULL_HANDLER */

int main(void)
{
	/* The SM8750 under k27 0100: eight CPUs of one type in two die clusters, all up. */
	build_topology(6, 2, 0, true);
	reset_model();
	start_cpus();
	CHECK(ml_get_cpu_types() == (1u << CLUSTER_TYPE_P));

#ifdef PIANO_TEST_FULL_HANDLER
	/* Landmine 1, shown: with one type the kernel's own level 1 has no type to name. */
	CHECK(child_stops(ask_for_level_one));
#endif

	/* piano-oryon-perflevels unset (and 1): two levels, the Prime cluster first */
	CHECK(piano_hw_split_levels());
	CHECK(piano_hw_nperflevels(1) == 2);
	check_level(0, 2, PIANO_PERFLEVEL_PRIME_CPUS, PIANO_PERFLEVEL_PRIME_CPUS, "Performance");
	check_level(1, 6, PIANO_PERFLEVEL_PERF_CPUS, PIANO_PERFLEVEL_PERF_CPUS, "Efficiency");
	check_level_absent(2);
	check_level_absent(7);
	check_level_absent(-1);
#ifdef PIANO_TEST_FULL_HANDLER
	check_oids_outside_the_levels(2, CLUSTER_TYPE_P, true);
#endif

	/* a CPU taken down counts where it is: the other level and the totals do not move */
	cpu_down(7);
	check_level(0, 1, PIANO_PERFLEVEL_PRIME_CPUS, PIANO_PERFLEVEL_PRIME_CPUS, "Performance");
	check_level(1, 6, PIANO_PERFLEVEL_PERF_CPUS, PIANO_PERFLEVEL_PERF_CPUS, "Efficiency");
#ifdef PIANO_TEST_FULL_HANDLER
	check_oids_outside_the_levels(2, CLUSTER_TYPE_P, true);
#endif
	cpu_up(7);

	arg_perflevels_found = 1;
	arg_perflevels = 0;
	/* piano-oryon-perflevels=0: the one level of today (its L2 count is the first cluster's: the kernel stops there) */
	CHECK(!piano_hw_split_levels());
	CHECK(piano_hw_nperflevels(1) == 1);
#ifdef PIANO_TEST_FULL_HANDLER
	check_level(0, 8, 8, PIANO_PERFLEVEL_PERF_CPUS, "Performance");
	check_level_absent(1);
	check_oids_outside_the_levels(1, CLUSTER_TYPE_P, false);
#endif

	/* any other value keeps the two levels */
	arg_perflevels = 2;
	CHECK(piano_hw_split_levels());
	check_level(0, 2, PIANO_PERFLEVEL_PRIME_CPUS, PIANO_PERFLEVEL_PRIME_CPUS, "Performance");

	/* k27 0100 off: the ADT's E and P answer themselves, as before the patch */
	arg_perflevels_found = 0;
	piano_oryon_topology = false;
	build_topology(6, 2, 0, false);
	start_cpus();
	CHECK(ml_get_cpu_types() == ((1u << CLUSTER_TYPE_E) | (1u << CLUSTER_TYPE_P)));
	CHECK(!piano_hw_split_levels());
#ifdef PIANO_TEST_FULL_HANDLER
	check_level(0, 2, 2, 2, "Performance");
	/* the E level by the stock switch: its own type's geometry */
	CHECK(ASK_INT(1, HW_PERFLEVEL_PHYSICALCPU) == 6);
	CHECK(ASK_INT(1, HW_PERFLEVEL_LOGICALCPU) == 6);
	CHECK(ASK_INT(1, HW_PERFLEVEL_PHYSICALCPUMAX) == 6);
	CHECK(ASK_INT(1, HW_PERFLEVEL_LOGICALCPUMAX) == 6);
	ASK_INT(1, HW_PERFLEVEL_L1ICACHESIZE);
	CHECK(calls_get_info == 0 && calls_get_info_type[CLUSTER_TYPE_E] == 1);
	CHECK(ASK_INT(1, HW_PERFLEVEL_L1ICACHESIZE) == (int32_t)kPrimeL1I);
	CHECK(ASK_INT(1, HW_PERFLEVEL_L1DCACHESIZE) == (int32_t)kPrimeL1D);
	CHECK(ASK_INT(1, HW_PERFLEVEL_L2CACHESIZE) == (int32_t)kModelEL2);
	CHECK(ASK_INT(1, HW_PERFLEVEL_CPUSPERL2) == 6);
	CHECK(ask(1, HW_PERFLEVEL_L3CACHESIZE).error == EINVAL);
	CHECK(ask(1, HW_PERFLEVEL_CPUSPERL3).error == EINVAL);
	{
		struct answer a = ask(1, HW_PERFLEVEL_NAME);
		CHECK(a.error == 0 && strcmp(a.v.s, "Efficiency") == 0);
	}
	check_level_absent(2);
	check_oids_outside_the_levels(2, CLUSTER_TYPE_E, false);
#endif

	/* other shapes, k27 0100 on: the kernel's own answer */
	piano_oryon_topology = true;
	build_topology(4, 4, 0, true);
	start_cpus();
	CHECK(!piano_hw_split_levels());
	build_topology(6, 2, 2, true);
	start_cpus();
	CHECK(!piano_hw_split_levels());
	build_topology(8, 0, 0, true);
	start_cpus();
	CHECK(!piano_hw_split_levels());

	build_topology(6, 2, 0, true);
	start_cpus();
	CHECK(piano_hw_split_levels());

	check_cpufamily();
	check_sme_policy();
#ifdef PIANO_TEST_FULL_HANDLER
	check_commpage_sme_bits();
#endif

	printf("piano-perflevel: %u checks passed (%s)\n", checks,
#ifdef PIANO_TEST_FULL_HANDLER
	    "the staged tree's real handler, counter, family reader and commpage word");
#else
	    "the patch's policy and added functions");
#endif
	return 0;
}
