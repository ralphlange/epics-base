#!/usr/bin/env perl
#*************************************************************************
# Copyright (c) 2026 ITER Organization.
# SPDX-License-Identifier: EPICS
# EPICS BASE is distributed subject to a Software License Agreement found
# in file LICENSE that is included with this distribution.
#*************************************************************************

# Reconnection through real CA gateways after a long IOC outage
#
#   client -> gateway 1 -> gateway 2 -> gateway 3 -> softIocs (RSRV)
#
# All on the loopback interface, each tier on its own ports with its
# own caRepeater (tier k: server port P+2k, repeater port P+2k+1).
# Timeline: the client connects all PVs, then all IOCs are shut down
# for longer than the gateways' time constants, then they all restart
# at the same time. Reports how the client reconnects, and the search
# load seen at the client tier and at the IOC tier.
#
# Author: Ralph Lange

use strict;
use warnings;

use FindBin qw($Bin);
use Getopt::Long;
use IO::Socket::INET;
use POSIX qw(:sys_wait_h);
use Time::HiRes qw(sleep time);

my @origArgs = @ARGV;
my %o = (
    gateway  => "$ENV{HOME}/work/EPICS/ca-gateway/bin/linux-x86_64/gateway",
    gwlib    => '',          # LD_LIBRARY_PATH for the gateways
    gwalgo   => 'LEGACY',
    algo     => 'LEGACY',    # client
    sizes    => '40000x2,15000x3,4000x5,500x10',
    port     => 27064,
    chain    => 3,
    upmax    => 900,         # s to wait for the initial connection
    hold     => 60,          # s connected before the shutdown
    down     => 1200,        # s IOCs down
    observe  => 3600,        # s after the restart
    inactive => 600,         # gateway inactive/disconnect timeout
    dead     => 120,         # gateway dead timeout
    connect  => 1,           # gateway connect timeout
    dir      => '',
    bindir   => '',
    casw     => 0,           # log beacon anomalies seen at each tier
);
GetOptions(\%o, 'gateway=s', 'gwlib=s', 'gwalgo=s', 'algo=s', 'sizes=s',
    'port=i', 'chain=i', 'upmax=i', 'hold=i', 'down=i', 'observe=i',
    'inactive=i', 'dead=i', 'connect=i', 'dir=s', 'bindir=s', 'casw')
    or die "usage: $0 [--algo LEGACY|RING] [--gwalgo ..] [--gwlib DIR] "
         . "[--down s] [--observe s] [--dir DIR] ...\n";

# Run in a private network namespace if possible, as searchBench.pl:
# concurrent runs on the same ports do not see each other. The CA
# server library of the gateways needs an interface that can broadcast,
# which the loopback interface can't: add a dummy one (all traffic still
# goes through the loopback interface).
if (!$ENV{SEARCHBENCH_NETNS}) {
    $ENV{SEARCHBENCH_NETNS} = 1;
    if (system('unshare -rn true 2>/dev/null') == 0) {
        exec 'unshare', '-rn', 'sh', '-c',
            'ip link set lo up && ip link add dummy0 type dummy && '
          . 'ip addr add 10.99.0.1/24 brd + dev dummy0 && '
          . 'ip link set dummy0 up && exec "$0" "$@"',
            $^X, $0, @origArgs;
    }
    print STDERR "No private network namespace, using the host's loopback\n";
}
die "Datagrams from 127.0.1.1 to 127.0.0.1 are lost\n" if !loopbackWorks();

sub loopbackWorks {
    my $rx = IO::Socket::INET->new(Proto => 'udp', LocalAddr => '127.0.0.1')
        or return 0;
    my $tx = IO::Socket::INET->new(Proto => 'udp', LocalAddr => '127.0.1.1',
        PeerAddr => '127.0.0.1', PeerPort => $rx->sockport) or return 0;
    $tx->send('probe');
    my $rin = '';
    vec($rin, fileno($rx), 1) = 1;
    return select($rin, undef, undef, 0.5) > 0;
}

# Executables
my $arch = $ENV{EPICS_HOST_ARCH} || 'linux-x86_64';
my $bindir = $o{bindir} || (grep { -x "$_/searchBenchClient" }
    ("$Bin/O.$arch", glob("$Bin/O.*")))[0]
    or die "Can't find searchBenchClient\n";
my $top = "$Bin/../../../..";
my ($repeater) = grep { -x } ("$top/bin/$arch/caRepeater");
my ($softIoc) = grep { -x } ("$top/bin/$arch/softIoc");
my ($casw) = grep { -x } ("$top/bin/$arch/casw");
my ($softDbd) = grep { -r } ("$top/dbd/softIoc.dbd");
die "Can't find caRepeater / softIoc\n" unless $repeater && $softIoc && $softDbd;
die "Can't find the gateway ($o{gateway})\n" unless -x $o{gateway};

my $dir = $o{dir} || "/tmp/realGateways-$$";
mkdir $dir unless -d $dir;
my $P = $o{port};
my $chain = $o{chain};

# IOCs and PV names: IOC k serves rg<k>:<n>
my @iocSizes;
for my $spec (split /,/, $o{sizes}) {
    my ($n, $times) = $spec =~ /^(\d+)(?:x(\d+))?$/ or die "bad --sizes\n";
    push @iocSizes, ($n) x ($times || 1);
}
open my $names, '>', "$dir/names.txt" or die;
for my $k (0 .. $#iocSizes) {
    open my $db, '>', "$dir/ioc$k.db" or die;
    for my $n (0 .. $iocSizes[$k] - 1) {
        print $db "record(ai, \"rg$k:$n\") {}\n";
        print $names "rg$k:$n\n";
    }
    close $db;
}
close $names;
my $nPvs = 0;
$nPvs += $_ for @iocSizes;
printf STDERR "%d IOCs, %d PVs, %d gateways, client %s, gateways %s\n",
    scalar @iocSizes, $nPvs, $chain, $o{algo}, $o{gwalgo};

# Common CA environment: loopback broadcasts only
$ENV{EPICS_CA_AUTO_ADDR_LIST} = 'NO';
$ENV{EPICS_CA_ADDR_LIST} = '127.255.255.255';
$ENV{EPICS_CAS_AUTO_BEACON_ADDR_LIST} = 'NO';
$ENV{EPICS_CAS_BEACON_ADDR_LIST} = '127.255.255.255';
delete $ENV{$_} for qw(EPICS_CA_NAME_SERVERS EPICS_CAS_INTF_ADDR_LIST
    EPICS_CA_MAX_SEARCH_PERIOD EPICS_CAS_SERVER_PORT EPICS_CAS_BEACON_PORT);

my @pids;
sub spawn {
    my ($out, $env, @cmd) = @_;
    my $pid = fork;
    die "fork: $!\n" unless defined $pid;
    if (!$pid) {
        $ENV{$_} = $env->{$_} for keys %$env;
        open STDIN, '<', '/dev/null';
        open STDOUT, '>', $out or die "$out: $!\n";
        open STDERR, '>&', \*STDOUT;
        exec @cmd or die "exec @cmd: $!\n";
    }
    push @pids, $pid;
    return $pid;
}
END { kill 'KILL', @pids if @pids; }

my $t0 = time;
printf STDERR "time base: %.3f (POSIX), %.3f (EPICS epoch)\n", $t0, $t0 - 631152000;
sub now { time - $t0 }
sub logT { printf STDERR "[%7.1f] %s\n", now(), shift }

# A system suspend invalidates the run: the client's clock includes it,
# the simulated servers' (monotonic) clocks do not
my $suspended = 0;
sub pause {
    my ($s) = @_;
    my $before = time;
    sleep $s;
    my $took = time - $before;
    if ($took > $s + 30) {
        $suspended = 1;
        logT(sprintf("WARNING: %.0fs passed during a %.0fs sleep "
            . "(system suspended?), the run is invalid", $took, $s));
    }
}

# Repeaters, one per tier
for my $k (0 .. $chain) {
    spawn("$dir/repeater$k.log", { EPICS_CA_REPEATER_PORT => $P + 2 * $k + 1 },
        $repeater);
}
sleep 0.5;

# IOCs (tier 'chain')
my %iocEnv = (
    EPICS_CA_SERVER_PORT  => $P + 2 * $chain,
    EPICS_CAS_SERVER_PORT => $P + 2 * $chain,
    EPICS_CAS_BEACON_PORT => $P + 2 * $chain + 1,
    EPICS_CA_REPEATER_PORT => $P + 2 * $chain + 1,
);
my @iocPids;
sub startIocs {
    @iocPids = ();
    for my $k (0 .. $#iocSizes) {
        push @iocPids, spawn("$dir/ioc$k.log", \%iocEnv,
            $softIoc, '-D', $softDbd, '-S', '-d', "$dir/ioc$k.db");
    }
}
sub stopIocs {
    kill 'TERM', @iocPids;
    waitpid $_, 0 for @iocPids;
}
startIocs();
sleep 3;

# Gateways: gateway k serves tier k-1, searches in tier k
open my $pvl, '>', "$dir/GATEWAY.pvlist" or die;
print $pvl "EVALUATION ORDER ALLOW, DENY\n.* ALLOW\n";
close $pvl;
my $total = $o{upmax} + $o{hold} + $o{down} + $o{observe};
for my $k (reverse 1 .. $chain) {
    mkdir "$dir/gw$k";
    my %env = (
        EPICS_CA_REPEATER_PORT => $P + 2 * $k + 1,
        EPICS_CAS_BEACON_PORT  => $P + 2 * ($k - 1) + 1,
        EPICS_CA_SEARCH_ALGORITHM => $o{gwalgo},
    );
    $env{LD_LIBRARY_PATH} = $o{gwlib} if $o{gwlib};
    spawn("$dir/gw$k.log", \%env, $o{gateway},
        '-home', "$dir/gw$k", '-pvlist', "$dir/GATEWAY.pvlist",
        '-sport', $P + 2 * ($k - 1), '-cport', $P + 2 * $k,
        '-cip', '127.255.255.255',
        '-connect_timeout', $o{connect}, '-dead_timeout', $o{dead},
        '-inactive_timeout', $o{inactive}, '-disconnect_timeout', $o{inactive});
}
sleep 2;

# Beacon anomaly watchers, one per tier (casw prints each anomaly)
if ($o{casw}) {
    for my $k (0 .. $chain) {
        spawn("$dir/casw$k.log", {
                EPICS_CA_REPEATER_PORT => $P + 2 * $k + 1,
                EPICS_CA_SERVER_PORT => $P + 2 * $k,
            }, $casw, '-i', 2);
    }
}

# Observers of the search load at the client tier and at the IOC tier
# (they end, printing their records, just after the client)
my $obsTime = $total + 5;
my $tObs = now();   # the observers' time base
my @obsPids = (
    spawn("$dir/obs-client.txt", {}, "$bindir/searchBenchIoc", '-n', 0,
        '-P', $P, '-t', $obsTime),
    spawn("$dir/obs-ioc.txt", {}, "$bindir/searchBenchIoc", '-n', 0,
        '-P', $P + 2 * $chain, '-t', $obsTime));

# Client
my $tc = now();
my $cliPid = spawn("$dir/client.txt", {
        EPICS_CA_SERVER_PORT => $P, EPICS_CA_REPEATER_PORT => $P + 1,
        EPICS_CA_SEARCH_ALGORITHM => $o{algo},
    }, "$bindir/searchBenchClient", '-f', "$dir/names.txt",
    '-t', $total, '-s', 10);
logT("client started");

sub connected {
    open my $f, '<', "$dir/client.txt" or return 0;
    my $n = 0;
    while (<$f>) { $n = $2 if /^PROGRESS (\d+) (\d+)/ }
    return $n;
}

# 1. initial connection
my $tUp;
while (now() - $tc < $o{upmax}) {
    pause(10);
    my $n = connected();
    if ($n >= $nPvs) { $tUp = now() - $tc; last }
}
logT(defined $tUp ? sprintf("all %d connected after %.0fs", $nPvs, $tUp)
                  : sprintf("only %d of %d connected", connected(), $nPvs));
my $tDown = $tc + $o{upmax} + $o{hold};
sleep 1 while now() < $tDown;

# 2. long outage
stopIocs();
logT("IOCs shut down");
my $tRestart = $tDown + $o{down};
while (now() < $tRestart) {
    my $left = $tRestart - now();
    pause($left < 60 ? $left : 60);
    logT(sprintf("down, %d connected", connected()));
}

# 3. all IOCs restart at once
startIocs();
logT("IOCs restarted");
while (waitpid($cliPid, WNOHANG) == 0) {
    pause(60);
    logT(sprintf("after restart, %d connected", connected()));
}
waitpid $_, 0 for @obsPids;
my %done = map { $_ => 1 } $cliPid, @obsPids;
@pids = grep { !$done{$_} } @pids;
logT("client done");

# Report from the client's connection bins and the observers
my (@bins);
open my $c, '<', "$dir/client.txt" or die;
while (<$c>) { push @bins, [ $1, $2, $3 ] if /^BIN (\S+) (\d+) (\d+)/ }
my $restartRel = $tRestart - $tc;
my ($cum, %t) = (0);
for my $b (@bins) {
    next if $b->[0] < $restartRel;
    $cum += $b->[1];
    for my $pct (10, 50, 90, 99, 100) {
        $t{$pct} //= $b->[0] + 0.1 - $restartRel if $cum >= $nPvs * $pct / 100;
    }
}
sub rates {
    my ($file, $from, $to) = @_;
    my %r;
    open my $f, '<', $file or return (0, 0);
    while (<$f>) { $r{$1} = [ $2, $3 ] if /^RATE (\d+) (\d+) (\d+)/ }
    my ($dg, $nm) = (0, 0);
    for my $s (int $from .. int($to) - 1) {
        next unless $r{$s};
        $dg += $r{$s}[0]; $nm += $r{$s}[1];
    }
    my $d = $to - $from || 1;
    return ($dg / $d, $nm / $d);
}
my $report = sprintf "Client %s, gateways %s, %d IOCs / %d PVs, outage %ds\n",
    $o{algo}, $o{gwalgo}, scalar @iocSizes, $nPvs, $o{down};
$report .= sprintf "initial connection: %s\n",
    defined $tUp ? sprintf('%.0fs', $tUp) : 'incomplete';
for my $pct (10, 50, 90, 99, 100) {
    $report .= sprintf "t%d after restart: %s\n", $pct,
        defined $t{$pct} ? sprintf('%.1fs', $t{$pct}) : 'never';
}
$report .= sprintf "connected at end: %d / %d\n", $cum, $nPvs;
for my $w ([ 'outage, last 5 min', $tRestart - 300, $tRestart ],
           [ 'first 5 min after restart', $tRestart, $tRestart + 300 ],
           [ 'whole observation', $tRestart, $tRestart + $o{observe} ]) {
    my ($label, $from, $to) = @$w;
    my @cl = rates("$dir/obs-client.txt", $from - $tObs, $to - $tObs);
    my @io = rates("$dir/obs-ioc.txt", $from - $tObs, $to - $tObs);
    $report .= sprintf "search load %s: client tier %.1f dg/s %.0f names/s, "
        . "IOC tier %.1f dg/s %.0f names/s\n", $label, @cl, @io;
}
$report .= "WARNING: system suspended during the run, results invalid\n"
    if $suspended;
print $report;
open my $rf, '>', "$dir/report.txt" or die;
print $rf $report;
close $rf;
