#!/usr/bin/env perl
# Probe Android's app seccomp filter from inside a bionilux guest.
#
# Usage: perl tests/seccomp_probe.pl [syscall-number ...]
#
# Why a fork per number: the filter's action is SECCOMP_RET_TRAP/KILL_PROCESS,
# so a trapped call cannot be caught in-process. The parent survives and reports
# which child died with SIGSYS. This is the probe used in issue #43; note that on
# arm64 116 is syslog/klogctl and sysinfo is 179 (see asm-generic/unistd.h).
#
# Defaults cover the calls the libc patch handles (99, 116, 179, 293, 439),
# the raw io_uring pair (425, 426), a known-good neighbour (98, futex) and
# clone3 (435) as a control.
#
# This probes raw kernel numbers. With the current runtime the handled numbers
# are answered by the preload's syscall() interposer and the child exits
# normally; run the probe with `env -u LD_PRELOAD` to observe the raw filter.
# A patched libc answers the named wrappers (sysinfo(3), klogctl(3)) with
# -ENOSYS without entering the kernel either way.
use strict;
use warnings;

my @numbers = @ARGV ? @ARGV : (98, 99, 116, 179, 293, 425, 426, 435, 439);
for my $nr (@numbers) {
    die "not a non-negative integer: $nr\n" unless $nr =~ /^\d+$/;
    my $pid = fork();
    if (!defined $pid) {
        printf "%d fork-failed: %s\n", $nr, $!;
        next;
    }
    if ($pid == 0) {
        # Deliberately raw: Perl's syscall() builtin enters the kernel with this
        # number; any libc wrapper would hide the number under test.
        syscall($nr, 0, 0, 0, 0, 0, 0);
        exit 0;
    }
    waitpid($pid, 0);
    my $status = $?;
    if ($status & 127) {
        printf "%d killed-by-signal-%d\n", $nr, $status & 127;
    } else {
        printf "%d exited-%d\n", $nr, $status >> 8;
    }
}
