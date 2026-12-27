// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Drives XNU's work_interval_ctl() as libsystem_kernel does: raw operation numbers and the 0x60 bytes of an instance.
// test-k27-work-interval.py puts the kernel's own sources in front of this file.
enum { DESTROY = 2, NOTIFY = 3, CREATE2 = 4, JOIN = 5, START = 6, UPDATE = 7, FINISH = 8 };
enum { ID, INSTANCE, BEGIN, END, DEADLINE, COMPLEXITY, FLAGS, WORDS = 12 };   // the instance libsystem passes, in 64-bit words
#define JOINABLE 1u
#define GROUP 2u
#define UNRESTRICTED 4u
#define AUDIO (1u << 28)
#define RENDER_SERVER (2u << 28)
#define CA_CLIENT (3u << 28)
#define COMPOSITOR (7u << 28)

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; fprintf(stderr, "line %d: %s\n", __LINE__, #x); } } while (0)

static int ctl(uint32_t op, uint64_t id, void *arg, size_t len)
{
	struct work_interval_ctl_args args = {op, id, (uint64_t)(uintptr_t)arg, len};
	int32_t retval = 0;
	return work_interval_ctl(NULL, &args, &retval);
}

struct created { uint64_t id; mach_port_name_t port; uint32_t flags; };
static int create(struct thread *t, uint32_t flags, struct created *c)
{
	running = t;
	*c = (struct created){.flags = flags};
	return ctl(CREATE2, 0, c, sizeof(*c));
}
static int join(struct thread *t, mach_port_name_t port) { running = t; return ctl(JOIN, port, NULL, 0); }
static int instance(struct thread *t, uint32_t op, uint64_t id, uint64_t *words) { running = t; return ctl(op, id, words, 0x60); }
static void drop_port(mach_port_name_t name)
{
	struct ipc_port *port = names[name];
	names[name] = NULL;
	intervalPortOps.iko_op_no_senders(port, 1);
}

// The performance controller: keeps what it was told and numbers the instances.
static struct perfcontrol_work_interval_instance told;
static perfcontrol_state_t toldState;
static unsigned calls;
static uint64_t lastInstance = 70;
static void controller(perfcontrol_state_t state, perfcontrol_work_interval_instance_t i)
{
	++calls;
	toldState = state;
	if (i->ctl == WORK_INTERVAL_START) i->instance_id = ++lastInstance;
	told = *i;
}
static void registerController(unsigned long version, sched_perfcontrol_work_interval_ctl_t fn)
{
	struct sched_perfcontrol_callbacks cb = {.version = version, .work_interval_ctl = fn};
	sched_perfcontrol_register_callbacks(&cb, 0);
}

static struct thread_group audioHome = {.tg_id = 1, .refs = 1}, appHome = {.tg_id = 2, .refs = 1};
static struct thread_group screenHome = {.tg_id = 3, .refs = 1, .tg_flags = THREAD_GROUP_FLAGS_CRITICAL | THREAD_GROUP_FLAGS_STRICT_TIMERS};
static struct task audio = {.uniqueid = 11, .version = 1, .pid = 101, .cred = {.uid = 202, .entitled = true}};
static struct task app = {.uniqueid = 12, .version = 1, .pid = 102, .app = true, .cred = {.uid = 501}};
static struct task screen = {.uniqueid = 13, .version = 1, .pid = 103, .cred = {.uid = 88, .entitled = true}};
static struct thread io = {.task = &audio, .thread_id = 1001, .sched_mode = TH_MODE_REALTIME, .home = &audioHome, .thread_group = &audioHome};
static struct thread io2 = {.task = &audio, .thread_id = 1002, .sched_mode = TH_MODE_REALTIME, .home = &audioHome, .thread_group = &audioHome};
static struct thread guest = {.task = &app, .thread_id = 1003, .sched_mode = TH_MODE_REALTIME, .home = &appHome, .thread_group = &appHome};
static struct thread window = {.task = &screen, .thread_id = 1004, .sched_mode = TH_MODE_TIMESHARE, .home = &screenHome, .thread_group = &screenHome};

static void fill(uint64_t *w, uint64_t id)
{
	memset(w, 0xa5, WORDS * sizeof(*w));
	w[ID] = id; w[INSTANCE] = 0xdead; w[BEGIN] = 1000; w[END] = 0; w[DEADLINE] = 3000; w[COMPLEXITY] = 7;
	w[FLAGS] = 0xa5a5a5a500000000ull | AUDIO | GROUP | JOINABLE;
}

// What coreaudiod's I/O thread does for each buffer, with and without a controller that takes instances.
static void test_lifecycle(void)
{
	struct created c;
	uint64_t w[WORDS], before[WORDS];
	CHECK(create(&io, AUDIO | GROUP | JOINABLE, &c) == 0 && c.id && c.port);
	CHECK(join(&io, c.port) == 0 && io.thread_group->tg_id >= 100);

	for (unsigned version = 0; version <= 5; version += 5) {      // none registered, then PianoThermal's version 5 table
		if (version) registerController(version, controller);
		fill(w, c.id);
		memcpy(before, w, sizeof(w));
		before[INSTANCE] = 0;                                  // nothing took it: libsystem reads 0 as nothing to finish
		calls = 0;
		CHECK(instance(&io, START, c.id, w) == 0);
		CHECK(!memcmp(before, w, sizeof(w)));
		CHECK(instance(&io, UPDATE, c.id, w) == 0 && instance(&io, FINISH, c.id, w) == 0);
		CHECK(calls == 0);
	}

	registerController(SCHED_PERFCONTROL_CALLBACKS_VERSION_CURRENT, controller);
	for (unsigned i = 0; i < 3; ++i) {
		fill(w, c.id);
		memcpy(before, w, sizeof(w));
		calls = 0;
		CHECK(instance(&io, START, c.id, w) == 0 && calls == 1);
		CHECK(w[INSTANCE] == lastInstance);
		before[INSTANCE] = w[INSTANCE];
		CHECK(!memcmp(before, w, sizeof(w)));                  // the ID and nothing else is written back
		CHECK(told.ctl == WORK_INTERVAL_START && told.work_interval_id == c.id && told.start == 1000 && told.deadline == 3000);
		CHECK(told.finish == 0 && told.complexity == 7 && told.create_flags == (AUDIO | GROUP | JOINABLE));
		CHECK(told.thread_id == io.thread_id && toldState == &io.perfctl);
		CHECK(told.thread_group_id == io.thread_group->tg_id && told.thread_group_data == io.thread_group);

		w[DEADLINE] = 3500; w[COMPLEXITY] = 9;
		CHECK(instance(&io, UPDATE, c.id, w) == 0 && calls == 2);
		CHECK(told.ctl == WORK_INTERVAL_UPDATE && told.instance_id == lastInstance && told.deadline == 3500 && told.complexity == 9);
		w[END] = 2800;
		memcpy(before, w, sizeof(w));
		CHECK(instance(&io, FINISH, c.id, w) == 0 && calls == 3);
		CHECK(told.ctl == WORK_INTERVAL_FINISH && told.instance_id == lastInstance && told.finish == 2800);
		CHECK(!memcmp(before, w, sizeof(w)));
	}
	CHECK(join(&io, MACH_PORT_NULL) == 0 && io.thread_group == &audioHome);
	drop_port(c.port);
	CHECK(liveIntervals == 0 && liveGroups == 0);
}

static void test_refusals(void)
{
	struct created c, other;
	uint64_t w[WORDS];
	CHECK(create(&io, AUDIO | GROUP | JOINABLE, &c) == 0 && create(&io, AUDIO | GROUP | JOINABLE, &other) == 0);
	CHECK(join(&io, c.port) == 0);
	calls = 0;
	for (uint32_t op = START; op <= FINISH; ++op) {
		fill(w, c.id);
		running = &io;
		CHECK(ctl(op, 0, w, 0x60) == EINVAL);
		CHECK(ctl(op, c.id, NULL, 0x60) == EINVAL);
		CHECK(ctl(op, c.id, w, 0x37) == EINVAL);
		unmapped = (uint8_t *)w + 0x30;
		CHECK(ctl(op, c.id, w, 0x60) == EFAULT);
		unmapped = NULL;
		CHECK(instance(&io, op, other.id, w) == EINVAL);       // a real interval, but not the one this thread joined
		CHECK(instance(&io2, op, c.id, w) == EINVAL);          // same task, not joined
		CHECK(join(&guest, c.port) == 0);
		CHECK(instance(&guest, op, c.id, w) == EINVAL);        // joined by the port, but not the creating task
		CHECK(join(&guest, MACH_PORT_NULL) == 0);
		++audio.version;                                       // the process has exec'd: its ID is the same, its version is not
		CHECK(instance(&io, op, c.id, w) == EINVAL);
		--audio.version;
		CHECK(w[INSTANCE] == 0xdead);
	}
	CHECK(calls == 0);
	fill(w, c.id);
	readOnly = true;
	CHECK(instance(&io, START, c.id, w) == EFAULT);
	readOnly = false;
	CHECK(join(&io2, c.port) == 0 && instance(&io2, START, c.id, w) == 0 && told.thread_id == io2.thread_id);
	running = &io;
	CHECK(ctl(START, c.id, w, 0x38) == 0);
	CHECK(ctl(1, 0, NULL, 0) == ENOTSUP && ctl(0x40, c.id, w, 0x60) == ENOTSUP);
	CHECK(join(&io, MACH_PORT_NULL) == 0 && join(&io2, MACH_PORT_NULL) == 0);
	drop_port(c.port);
	drop_port(other.port);
	CHECK(liveIntervals == 0 && liveGroups == 0 && audioHome.refs == 1 && appHome.refs == 1);
}

// An instance in flight when its thread leaves, dies or loses the port.
static void test_teardown(void)
{
	struct created c;
	uint64_t w[WORDS];
	for (unsigned how = 0; how < 3; ++how) {
		CHECK(create(&io, AUDIO | GROUP | JOINABLE, &c) == 0 && join(&io, c.port) == 0);
		fill(w, c.id);
		CHECK(instance(&io, START, c.id, w) == 0 && w[INSTANCE] == lastInstance);
		if (how == 2) {
			drop_port(c.port);                             // the thread's own reference keeps the interval
			CHECK(liveIntervals == 1 && instance(&io, FINISH, c.id, w) == 0 && told.instance_id == lastInstance);
		}
		if (how == 1) CHECK(work_interval_thread_terminate(&io) == KERN_SUCCESS);
		else CHECK(join(&io, MACH_PORT_NULL) == 0);
		calls = 0;
		CHECK(instance(&io, FINISH, c.id, w) == EINVAL && instance(&io, UPDATE, c.id, w) == EINVAL && calls == 0);
		if (how != 2) drop_port(c.port);
		CHECK(liveIntervals == 0 && liveGroups == 0 && io.thread_group == &audioHome && audioHome.refs == 1);
	}
	// One that is created already joined ends with DESTROY and gives its home group back.
	CHECK(create(&io, AUDIO, &c) == 0 && c.port == MACH_PORT_NULL && audioHome.refs == 2);
	fill(w, c.id);
	CHECK(instance(&io, START, c.id, w) == 0 && instance(&io, FINISH, c.id, w) == 0);
	running = &io;
	CHECK(ctl(DESTROY, c.id, NULL, 0) == 0 && instance(&io, FINISH, c.id, w) == EINVAL);
	CHECK(liveIntervals == 0 && audioHome.refs == 1);
}

static void finish_with(struct created *c) { if (c->port) drop_port(c->port); }

// Who may create what: macOS's rule. The privilege comes from the policy, never from this kernel.
static void test_privilege(void)
{
	struct created c;
	CHECK(create(&guest, AUDIO | GROUP | JOINABLE, &c) == EPERM && !c.id);
	CHECK(create(&guest, RENDER_SERVER | GROUP | JOINABLE, &c) == EPERM && create(&guest, COMPOSITOR | GROUP | JOINABLE, &c) == EPERM);
	CHECK(liveIntervals == 0 && liveGroups == 0);
	CHECK(create(&guest, AUDIO | GROUP | JOINABLE | UNRESTRICTED, &c) == 0);
	finish_with(&c);
	CHECK(create(&guest, GROUP | JOINABLE | UNRESTRICTED, &c) == 0);
	finish_with(&c);
	CHECK(create(&guest, CA_CLIENT | JOINABLE, &c) == 0);
	finish_with(&c);
	CHECK(create(&guest, RENDER_SERVER | GROUP | JOINABLE | UNRESTRICTED, &c) == EINVAL);
	CHECK(create(&guest, AUDIO | JOINABLE | UNRESTRICTED, &c) == EINVAL);
	app.cred.uid = 0;                                              // root
	CHECK(create(&guest, AUDIO | GROUP | JOINABLE, &c) == 0);
	finish_with(&c);
	app.cred.uid = 501;
	audio.cred.denied = true;
	CHECK(create(&io, AUDIO | GROUP | JOINABLE, &c) == EPERM);
	audio.cred.denied = false;
	CHECK(liveIntervals == 0 && liveGroups == 0 && appHome.refs == 1);
}

static void test_compositor(void)
{
	const uint32_t ui = THREAD_GROUP_FLAGS_CRITICAL | THREAD_GROUP_FLAGS_STRICT_TIMERS, types[] = {RENDER_SERVER, COMPOSITOR};
	struct created c;
	uint64_t w[WORDS];
	for (unsigned i = 0; i < 2; ++i) {
		CHECK(create(&window, types[i] | GROUP | JOINABLE, &c) == 0 && join(&window, c.port) == 0);
		CHECK(window.thread_group->tg_flags == ui);
		fill(w, c.id);
		CHECK(instance(&window, START, c.id, w) == 0 && told.thread_group_data == window.thread_group);
		CHECK(join(&window, MACH_PORT_NULL) == 0);
		drop_port(c.port);
	}
	CHECK(create(&io, AUDIO | GROUP | JOINABLE, &c) == 0 && join(&io, c.port) == 0 && io.thread_group->tg_flags == 0);
	CHECK(join(&io, MACH_PORT_NULL) == 0);
	drop_port(c.port);
	CHECK(liveIntervals == 0 && liveGroups == 0 && screenHome.refs == 1);
}

int main(void)
{
	test_lifecycle();
	test_refusals();
	test_teardown();
	test_privilege();
	test_compositor();
	sched_perfcontrol_register_callbacks(NULL, 0);
	printf("work intervals: %u checks, %u failures\n", checks, failures);
	return failures != 0;
}
