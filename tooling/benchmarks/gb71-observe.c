// SPDX-License-Identifier: GPL-2.0-or-later
// macOS: cc -O2 -Wall -Wextra -Werror gb71-observe.c -o gb71-observe
// gb71-observe NEW.tsv /path/to/geekbench_aarch64 --cpu [original arguments]
// Observe a direct child. No sysctl writes, policy changes, task ports or polling.
// Snapshot times mark console output, which can include setup and inter-test gaps.
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <util.h>

extern char **environ;

static void state_column(FILE *out, const char *name)
{
    char state[8192] = {0};
    size_t size = sizeof(state) - 1;
    if (sysctlbyname(name, state, &size, NULL, 0)) strcpy(state, "NA");
    for (char *s = state; *s; ++s)
        if (*s == '\t' || *s == '\r' || *s == '\n') *s = ' ';
    fprintf(out, "\t%s", state);
}

static void snapshot(FILE *out, pid_t pid, const char *phase, const char *marker)
{
    struct proc_taskinfo task = {0};
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    int got = proc_pidinfo(pid, PROC_PIDTASKINFO, 0, &task, sizeof(task));
    fprintf(out, "%llu\t%s\t%s\t", now, phase, marker);
    if (got >= (int)sizeof(task)) {
        fprintf(out, "%llu\t%llu\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t%d\t",
                task.pti_total_user, task.pti_total_system, task.pti_faults, task.pti_pageins,
                task.pti_cow_faults, task.pti_csw, task.pti_syscalls_mach, task.pti_syscalls_unix,
                task.pti_threadnum, task.pti_numrunning);
    } else {
        fputs("NA\tNA\tNA\tNA\tNA\tNA\tNA\tNA\tNA\tNA\t", out);
    }

    // CPU ticks and Prime picks cover the entire system. Never count them
    // as the child's placement. All cores are P-type for XNU recount.
    natural_t cores = 0;
    mach_msg_type_number_t words = 0;
    processor_info_array_t data = NULL;
    mach_port_t host = mach_host_self();
    if (host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cores, &data, &words) == KERN_SUCCESS) {
        processor_cpu_load_info_t loads = (processor_cpu_load_info_t)data;
        for (natural_t i = 0; i < cores && i < words / PROCESSOR_CPU_LOAD_INFO_COUNT; ++i) {
            const natural_t *ticks = loads[i].cpu_ticks;
            fprintf(out, "%s%u:%u/%u/%u", i ? "," : "", i, ticks[CPU_STATE_USER],
                    ticks[CPU_STATE_SYSTEM], ticks[CPU_STATE_NICE]);
        }
        vm_deallocate(mach_task_self(), (vm_address_t)data, (vm_size_t)words * sizeof(*data));
    } else {
        fputs("NA", out);
    }
    vm_statistics64_data_t vm = {0};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    int have_vm = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&vm, &count) == KERN_SUCCESS &&
                  count >= HOST_VM_INFO64_REV0_COUNT;
    mach_port_deallocate(mach_task_self(), host);
    const char *names[] = {"machdep.piano_prime_pset_picks", "machdep.piano_prime_spill_picks"};
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        uint64_t value = 0;
        size_t size = sizeof(value);
        if (!sysctlbyname(names[i], &value, &size, NULL, 0) && size == sizeof(value))
            fprintf(out, "\t%llu", value);
        else
            fputs("\tNA", out);
    }
    const char *states[] = {"machdep.piano_cpufreq_state", "machdep.piano_gpu_state",
                            "machdep.piano_gpu_idle_votes_state"};
    for (unsigned i = 0; i < sizeof(states) / sizeof(*states); ++i) {
        state_column(out, states[i]);
    }
    if (have_vm)
        fprintf(out, "\t%llu\t%llu", vm.faults, vm.zero_fill_count);
    else
        fputs("\tNA\tNA", out);
    state_column(out, "machdep.piano_oryon_prime_stats");
    int census = 0;
    size_t size = sizeof(census);
    if (sysctlbyname("machdep.piano_vmfault_census", &census, &size, NULL, 0)) {
        fputs("\tNA\tNA", out);
    } else {
        fprintf(out, "\t%d", census);
        if (census)
            state_column(out, "machdep.piano_vmfault_census_stats");
        else
            fputs("\tNA", out);
    }
    fputc('\n', out);
    fflush(out);
}

static void hardware(FILE *out)
{
    // Read through libsyscall so no commpage address is embedded here.
    uint64_t (*caps)(void) = dlsym(RTLD_DEFAULT, "_get_cpu_capabilities");
    if (caps)
        fprintf(out, "# commpage_cpu_capabilities64=0x%016llx\n", caps());
    else
        fputs("# commpage_cpu_capabilities64=NA\n", out);
    const char *names[] = {
        "machdep.piano_oryon_prime_pull",
        "hw.pagesize", "hw.cpufamily", "hw.nperflevels", "hw.cachelinesize", "hw.l1icachesize",
        "hw.l1dcachesize", "hw.l2cachesize", "hw.perflevel0.physicalcpu", "hw.perflevel0.cpusperl2",
        "hw.perflevel0.l1icachesize", "hw.perflevel0.l1dcachesize", "hw.perflevel0.l2cachesize",
        "hw.perflevel1.physicalcpu", "hw.perflevel1.cpusperl2", "hw.perflevel1.l1icachesize",
        "hw.perflevel1.l1dcachesize", "hw.perflevel1.l2cachesize", "hw.optional.arm.FEAT_BF16",
        "hw.optional.arm.FEAT_DotProd", "hw.optional.arm.FEAT_I8MM", "hw.optional.arm.FEAT_FP16",
        "hw.optional.arm.FEAT_LSE", "hw.optional.arm.FEAT_FHM", "hw.optional.arm.FEAT_JSCVT",
        "hw.optional.arm.FEAT_FCMA", "hw.optional.arm.FEAT_SHA3", "hw.optional.arm.FEAT_SHA512",
        "hw.optional.arm.FEAT_AES", "hw.optional.arm.FEAT_SME", "hw.optional.arm.FEAT_SME2",
        "hw.optional.AdvSIMD", "hw.optional.AdvSIMD_HPFPCvt", "hw.optional.armv8_crc32",
        "hw.optional.arm.AdvSIMD", "hw.optional.arm.AdvSIMD_HPFPCvt",
        "hw.optional.arm.FEAT_PMULL", "hw.optional.arm.FEAT_SHA1", "hw.optional.arm.FEAT_SHA256"
    };
    for (unsigned i = 0; i < sizeof(names) / sizeof(*names); ++i) {
        uint64_t value = 0;
        size_t size = sizeof(value);
        if (!sysctlbyname(names[i], &value, &size, NULL, 0))
            fprintf(out, "# %s=%llu\n", names[i], value);
        else
            fprintf(out, "# %s=NA\n", names[i]);
    }
}

static int trace(FILE *out, pid_t pid, FILE *stream)
{
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    fprintf(out, "# pid=%d mach_timebase=%u/%u clk_tck=%ld\n", pid, tb.numer, tb.denom, sysconf(_SC_CLK_TCK));
    fputs("uptime_ns\tphase\tmarker\tuser_mach\tsystem_mach\tfaults\tpageins\tcow\tcsw\tmach_calls\tunix_calls"
          "\tthreads\trunning\tsystem_cpu_user_system_nice_ticks\tprime_picks\tspill_picks\tcpufreq\tgpu\tgpu_idle_votes"
          "\tsystem_faults\tsystem_zero_fill_pages\tprime_stats\tvmfault_census\tvmfault_stats\n", out);
    const char *phase = "startup";
    snapshot(out, pid, phase, "start");
    char *line = NULL;
    size_t cap = 0;
    ssize_t n;
    while ((n = getline(&line, &cap, stream)) >= 0) {
        fwrite(line, 1, (size_t)n, stdout);
        fflush(stdout);
        char *s = line + strspn(line, " \t");
        s[strcspn(s, "\r\n")] = 0;
        if (!strcmp(s, "Single-Core") || !strcmp(s, "Multi-Core"))
            phase = *s == 'S' ? "SC" : "MC";
        else if (!strncmp(s, "Running ", 8)) {
            for (char *p = s; *p; ++p) if (*p == '\t') *p = ' ';
            snapshot(out, pid, phase, s + 8);
        } else if (!strncmp(s, "Uploading results", 17) || !strcmp(s, "Benchmark Summary")) {
            if (strcmp(phase, "done")) snapshot(out, pid, phase, "end");
            phase = "done";
        }
    }
    int failed = ferror(stream) && errno != EIO;  // PTY hangup may return EIO
    free(line);
    return failed;
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        fprintf(stderr, "Usage: %s NEW.tsv EXECUTABLE [args...]\n", argv[0]);
        return 64;
    }
    // The spawn actions assume all newly opened descriptors are above stderr.
    if (fcntl(STDIN_FILENO, F_GETFD) < 0 || fcntl(STDOUT_FILENO, F_GETFD) < 0 ||
        fcntl(STDERR_FILENO, F_GETFD) < 0) return 1;
    int fd = open(argv[1], O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE *out = fd < 0 ? NULL : fdopen(fd, "w");
    if (!out) { perror("trace"); return 1; }

    // A terminal keeps progress line-buffered. Disable output conversion
    // so the caller can save the original console bytes on stdout.
    hardware(out);
    int master, slave;
    struct termios term;
    if (openpty(&master, &slave, NULL, NULL, NULL) || tcgetattr(slave, &term)) {
        perror("openpty");
        return 1;
    }
    term.c_oflag &= ~OPOST;
    if (tcsetattr(slave, TCSANOW, &term)) { perror("tcsetattr"); return 1; }
    FILE *stream = fdopen(master, "r");
    if (!stream) { perror("fdopen"); return 1; }
    posix_spawn_file_actions_t actions;
    pid_t pid;
    int error = posix_spawn_file_actions_init(&actions);
    if (!error) error = posix_spawn_file_actions_addclose(&actions, master);
    if (!error) error = posix_spawn_file_actions_adddup2(&actions, slave, STDOUT_FILENO);
    if (!error) error = posix_spawn_file_actions_addclose(&actions, slave);
    if (!error) error = posix_spawnp(&pid, argv[2], &actions, NULL, &argv[2], environ);
    if (error) { fprintf(stderr, "spawn: %s\n", strerror(error)); return 1; }
    posix_spawn_file_actions_destroy(&actions);
    close(slave);
    const int readFailed = trace(out, pid, stream);
    fclose(stream);
    int status;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) { perror("waitpid"); return 1; }
    }
    int failed = readFailed || ferror(out) || ferror(stdout);
    if (fclose(out) || failed) { fprintf(stderr, "trace or console write failed\n"); return 1; }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
