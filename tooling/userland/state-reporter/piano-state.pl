#!/usr/bin/perl
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
# Origin: yzddmr6/onepluspad-2pro-macos image/bringup/erhai-state.sh (see UPSTREAM).
# PianoHelper owns this foreground child and its completion receipt. The seed owns time setting.
use strict;
use warnings;
use Fcntl qw(O_RDONLY O_WRONLY O_CREAT O_EXCL O_NONBLOCK O_NOFOLLOW);
use File::Find qw(find);
use JSON::PP;
use POSIX qw(strftime);
use Time::HiRes qw(clock_gettime CLOCK_MONOTONIC sleep);

sub kernel_value {
    my ($key) = @_;
    open(my $in, '-|', '/usr/sbin/sysctl', '-n', $key) or return 'unavailable';
    local $/;
    my $value = <$in>;
    return 'unavailable' unless close($in) && defined $value;
    $value =~ s/[\r\n]+\z//;
    return length($value) ? $value : 'unavailable';
}

sub read_boot_time {
    my $line = kernel_value('kern.boottime');
    return $line =~ /\bsec\s*=\s*(\d+)/ ? $1 : 0;
}
my $boot_time = 0;
open(STDOUT, '>', '/dev/console') or die "console: $!";
$| = 1;

# 0184's first cause can predate the last shutdown. Keep it with the trail.
# 0175 labels older or damaged records itself. Never replay console text as
# this boot's output or infer a panic from a line in the tail.
print "PIANO-RESET ", kernel_value('machdep.piano_last_halt'), "\n";
my $tail = kernel_value('machdep.piano_last_console_tail');
if ($tail =~ /\A(== PANIC of [^\r\n]+ ==)/) {
    print "PIANO-PANIC $1 see machdep.piano_last_console_tail\n";
}

# Only root reads that sysctl. PianoMonitor's problem report (which the user starts) takes this copy, which admins can read.
# An admin can write to /Library/Logs: never through a name that is already there.
my $last_console = '/Library/Logs/PianoLastConsole.log';
unlink $last_console;
if ($tail ne 'unavailable' && sysopen(my $copy, $last_console, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600)) {
    print {$copy} $tail, "\n";
    chown 0, 80, $copy;
    chmod 0640, $copy;
    close $copy;
}

my @services = qw(WindowServer loginwindow Dock Finder SystemUIServer opendirectoryd fskitd logd cryptexd apsd);
my (%read_file, %incomplete, %reported, %deferred);
my $last_window_pid = 0;
my $window_exits = 0;
my $budget = 6144;
my $window_reserve = 1792;
my $json = JSON::PP->new->utf8;

sub field {
    my ($value, $limit) = @_;
    return '-' unless defined $value && !ref $value && length $value;
    $value =~ s/[^ -~]/?/g;
    return substr($value, 0, $limit);
}

sub read_report {
    my ($path) = @_;
    # A user can replace an IPS between enumeration and open, including with a FIFO.
    sysopen(my $in, $path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK) or return (0);
    return (1) unless -f $in;
    binmode $in;
    my $first = <$in>;
    return (0) unless defined $first;
    my $header = eval { $json->decode($first) };
    if (ref($header) eq 'HASH') {
        # OSAnalytics submissionConfig.plist: bug_type 309 is a JSON crash report;
        # other IPS types (such as 298 Jetsam) have no threads array.
        return (1) if defined $header->{bug_type} && $header->{bug_type} ne '309';
        if (exists $header->{threads}) {
            return (1) unless ref($header->{threads}) eq 'ARRAY';
            return (1, $header, $header);
        }
        return (1) if defined $header->{app_name} && $reported{$header->{app_name}};
        local $/;
        my $rest = <$in>;
        if (!defined $rest || $rest !~ /\S/) {
            return (defined $header->{bug_type} ? 0 : 1);
        }
        my $body = eval { $json->decode($rest) };
        return (0) unless ref($body) eq 'HASH';
        return (1) unless ref($body->{threads}) eq 'ARRAY';
        return (1, $body, $header);
    }
    local $/;
    my $rest = <$in>;
    my $raw = $first . (defined $rest ? $rest : '');
    my ($head, $used) = eval { $json->decode_prefix($raw) };
    return (0) unless ref($head) eq 'HASH';
    return (1) if defined $head->{bug_type} && $head->{bug_type} ne '309';
    my $body = $head;
    if (!exists $body->{threads}) {
        $body = eval { $json->decode(substr($raw, $used)) };
    }
    return (0) unless ref($body) eq 'HASH';
    return (1) unless ref($body->{threads}) eq 'ARRAY';
    return (1, $body, $head);
}

sub crash_summary {
    my ($body, $name) = @_;
    my $threads = $body->{threads};
    my $index = $body->{faultingThread};
    ($index) = grep { $threads->[$_]{triggered} } 0 .. $#$threads unless defined $index;
    my $ex = $body->{exception} || {};
    my $term = $body->{termination} || {};
    my $reason = $term->{indicator} // $term->{reason};
    $reason //= join(' ', @{$term->{reasons}}) if ref($term->{reasons}) eq 'ARRAY';
    $reason //= join(' ', @{$term->{details}}) if ref($term->{details}) eq 'ARRAY';
    my $out = sprintf "PIANO-CRASH process=%s exception=%s signal=%s codes=%s termination=%s/%s reason=%s thread=%s\n",
        field($name, 70), field($ex->{type}, 40), field($ex->{signal}, 30), field($ex->{codes}, 80),
        field($term->{namespace}, 48), field($term->{code}, 30), field($reason, 160), field($index, 8);
    my $thread = defined $index ? $threads->[$index] : undef;
    my $frames = $thread ? ($thread->{frames} || []) : [];
    my $images = $body->{usedImages} || [];
    for my $n (0 .. $#$frames) {
        last if $n == 10;
        my $f = $frames->[$n];
        my $image = defined $f->{imageIndex} ? $images->[$f->{imageIndex}] : undef;
        $image ||= {};
        my $binary = $image->{name} // $image->{path} // $image->{uuid};
        $binary =~ s{.*/}{} if defined $binary;
        $out .= sprintf "  %02d %s+0x%x %s+%d\n", $n, field($binary, 44), $f->{imageOffset} // 0,
            field($f->{symbol}, 70), $f->{symbolLocation} // 0;
    }
    return $out;
}

sub new_reports {
    if ($budget <= 0) {
        %incomplete = ();
        return 0;
    }
    # XNU moves kern.boottime with wall-clock corrections. Poll on monotonic time.
    my $bt = read_boot_time();
    $boot_time = $bt if $bt;
    # An unavailable first sample must not let a retired file consume the
    # only notification for that process. Leave the scan pending.
    return undef unless $boot_time;
    my @roots = grep { -d $_ } ('/Library/Logs/DiagnosticReports', '/private/var/db',
        '/private/var/mobile/Library/Logs/CrashReporter', glob('/Users/*/Library/Logs/DiagnosticReports'));
    my (@paths, %modified, %stamp);
    {
        # Some protected directories are unreadable even to the system reporter.
        local $SIG{__WARN__} = sub {
            warn @_ unless $_[0] =~ /Can't opendir\(.*\): (?:Operation not permitted|Permission denied)/;
        };
        find({no_chdir => 1, wanted => sub {
            my $p = $File::Find::name;
            return unless $p =~ /\.ips\z/i && !$read_file{$p} && !-l $p;
            my @st = stat($p);
            return unless @st && -f _;
            if ($st[9] < $boot_time) {
                $read_file{$p} = 1;
                return;
            }
            $modified{$p} = $st[9];
            $stamp{$p} = "$st[7]:$st[9]";
            push @paths, $p;
        }}, @roots) if @roots;
    }
    # Print the first available WindowServer report even in a storm of unrelated crashes.
    @paths = sort { ($b =~ m{/WindowServer[-_]}i) <=> ($a =~ m{/WindowServer[-_]}i)
                    || $modified{$a} <=> $modified{$b} || $a cmp $b } @paths;
    my ($emitted, %next_incomplete) = (0);
    for my $path (@paths) {
        my ($complete, $body, $header) = read_report($path);
        if (!$complete) {
            # ReportCrash may still be writing this file; stop retrying if size and
            # mtime are unchanged across a full poll interval.
            if (defined $incomplete{$path} && $incomplete{$path} eq $stamp{$path}) {
                $read_file{$path} = 1;
            } else {
                $next_incomplete{$path} = $stamp{$path};
            }
            next;
        }
        $read_file{$path} = 1;
        next unless $body;
        my $name = $body->{procName} // $header->{app_name} // $header->{name};
        next unless defined $name && !ref $name;
        next if $reported{$name};
        # Malformed nested fields in one user report must not end the boot scan.
        my $summary = eval { crash_summary($body, $name) };
        next unless defined $summary;
        my $reserve = ($name eq 'WindowServer' || $reported{WindowServer}) ? 0 : $window_reserve;
        my $available = $budget - $reserve;
        my @lines = split /(?<=\n)/, $summary;
        if (length($lines[0]) > $available) {
            # Keep the path marked read until WindowServer releases its share.
            $deferred{$path} = 1 if $reserve && length($lines[0]) <= $budget;
            next;
        }
        $reported{$name} = 1;
        for my $line (@lines) {
            last if length($line) > $available;
            print $line;
            $available -= length($line);
            $budget -= length($line);
            $emitted = 1;
        }
        if ($name eq 'WindowServer' && %deferred) {
            delete $read_file{$_} for keys %deferred;
            %deferred = ();
        }
    }
    %incomplete = %next_incomplete;
    return $emitted;
}

sub window_exit_log {
    my ($previous, $current, $seconds) = @_;
    my $heading = "PIANO-WS-EXIT pid=$previous next=$current\n";
    # Leave room for a status line and for LF -> CRLF on the console.
    my $capacity = 2048 - length($heading) - 72;
    my @tail;
    my $bytes = 0;
    my $pid = open(my $pipe, '-|');
    unless (defined $pid) { print $heading, "log show: fork failed\n"; return; }
    if (!$pid) {
        open(STDERR, '>&', STDOUT) or exit 1;
        # A directory store can read persisted events without a live logd connection.
        my $start = strftime('%Y-%m-%d %H:%M:%S', localtime(time - $seconds));
        exec '/usr/bin/log', 'show', '--directory', '/private/var/db/diagnostics',
            '--start', $start, '--process', "$previous", '--info', '--no-pager', '--style', 'compact';
        exit 1;
    }
    local $SIG{ALRM} = sub { kill 'KILL', $pid; };
    alarm 10;  # Keep sampling even if logd stalls during a crash.
    while (my $line = <$pipe>) {
        $line =~ s/[\r\n]+\z//;
        next if !$line || $line =~ /^(?:Timestamp\s|Filtering the log data|Log\s+-\s+Default:|Activity\s+-)/;
        $line = substr($line, 0, 100) . ' ... ' . substr($line, -300) if length($line) > 405;
        push @tail, $line;
        $bytes += length($line) + 2;
        $bytes -= length(shift @tail) + 2 while @tail > 30 || $bytes > $capacity;
    }
    close $pipe;
    my $status = $?;
    alarm 0;
    print $heading, map { "$_\n" } @tail;
    print "PIANO-WS-LOG lines=", scalar(@tail), " wait_status=$status\n";
}

if (open(my $limits, '-|', '/usr/sbin/sysctl', 'kern.maxvnodes', 'kern.maxproc',
                  'kern.maxfiles', 'kern.maxfilesperproc', 'kern.nbuf')) {
    my @values = <$limits>;
    close $limits;
    chomp @values;
    print "PIANO-LIMITS ", join(' ', @values), "\n";
}
my $next = clock_gettime(CLOCK_MONOTONIC);
my $last_sample = $next;
my $healthy_passes = 0;
while (1) {
    my %running;
    my ($window_pid, $sampled) = (0, 0);
    if (open(my $ps, '-|', '/bin/ps', '-Aww', '-o', 'pid=,comm=')) {
        while (<$ps>) {
            chomp;
            next unless /^\s*(\d+)\s+(.+)$/;
            my ($pid, $name) = ($1, $2);
            $name =~ s{.*/}{};
            $running{$name} = 1;
            $window_pid = $pid if $name eq 'WindowServer';
        }
        $sampled = close $ps;
    }
    my $uid = (stat('/dev/console'))[4];
    my $user = !defined($uid) ? 'unknown' : ($uid == 0 ? 'root' : 'user');
    printf "PIANO-STATE uptime_s=%d %s console_user=%s\n", clock_gettime(CLOCK_MONOTONIC),
        join(' ', map { "$_=" . ($running{$_} // 0) } @services), $user;
    my $window_exited = 0;
    if ($sampled) {
        my $now = clock_gettime(CLOCK_MONOTONIC);
        if ($last_window_pid && $last_window_pid != $window_pid) {
            $window_exited = 1;
            if ($window_exits < 3) {
                ++$window_exits;
                my $seconds = int($now - $last_sample) + 5;
                window_exit_log($last_window_pid, $window_pid, $seconds > 20 ? $seconds : 20);
            }
        }
        $last_window_pid = $window_pid;
        $last_sample = $now;
    }
    my $reported_now = new_reports();
    if ($sampled && $running{WindowServer} && $running{Dock} && $running{Finder} && $running{SystemUIServer}
        && !$window_exited && defined $reported_now && !$reported_now && !%incomplete) {
        ++$healthy_passes;
        if ($healthy_passes >= 2) {
            # Sampling the desktop never clears the guard's attempt counter.
            print "PIANO-GUARD ", kernel_value('machdep.piano_boot_guard'), "\n";
            print "PIANO-STATE settled\n";
            last;
        }
    } else {
        $healthy_passes = 0;
    }
    $next += 15;
    my $now = clock_gettime(CLOCK_MONOTONIC);
    $next += 15 while $next <= $now;
    sleep($next - $now);
}
