#!/usr/bin/env perl
#*************************************************************************
# Copyright (c) 2026 ITER Organization.
# SPDX-License-Identifier: EPICS
# EPICS BASE is distributed subject to a Software License Agreement found
# in file LICENSE that is included with this distribution.
#*************************************************************************

# CA search benchmark driver
#
# Runs a set of scenarios, each once per search algorithm, using
# searchBenchIoc (simulated IOCs on 127.0.x.y) and searchBenchClient,
# all on the loopback interface, and prints a comparison table.
#
# Author: Ralph Lange

use strict;
use warnings;

use FindBin qw($Bin);
use Getopt::Long;
use POSIX qw(:sys_wait_h);
use Time::HiRes qw(sleep time);

my @algos = ('LEGACY', 'RING');
my $only = '';
my $quick = 0;
my $list = 0;
my $portBase = 25064;
my $out = '';
my $bindir = '';
my $keep = '';
my $verbose = 0;

GetOptions(
    'algo=s'     => sub { @algos = split /,/, uc $_[1] },
    'scenario=s' => \$only,
    'quick'      => \$quick,
    'list'       => \$list,
    'port=i'     => \$portBase,
    'out=s'      => \$out,
    'bindir=s'   => \$bindir,
    'keep=s'     => \$keep,
    'verbose'    => \$verbose,
) or usage();

sub usage {
    print STDERR <<"EOT";
Usage: $0 [options]
  --algo LEGACY,RING   algorithms to compare (default both)
  --scenario a,b       run only these scenarios (see --list)
  --quick              scaled down PV counts and run times
  --list               list scenarios and exit
  --port N             UDP/TCP server port; N+1 is the repeater port
  --out FILE           also write the report (Markdown) to FILE
  --bindir DIR         where searchBenchIoc/Client are (default: auto)
  --keep DIR           keep raw outputs of every run in DIR
  --verbose            show progress of the individual runs
EOT
    exit 1;
}

# Scenario definitions
#
#   iocs, pvs        number of simulated IOCs and PVs per IOC
#   missing          nonexistent PVs searched for by the client
#   time             run time (s)
#   ioc              extra searchBenchIoc options
#   client           extra searchBenchClient options
#   phases           [ label, start time, first IOC, last IOC ]
#                    connection latency is measured from start time
#                    for the PVs of the given IOCs
#   load             [ from, to ] window for the search load rate
#   q                overrides for --quick
my @scenarios = (
    {   name => 'one-ioc-few',
        desc => 'client start, one IOC, few PVs',
        iocs => 1, pvs => 100, time => 10,
    },
    {   name => 'one-ioc-many',
        desc => 'client start, one IOC, many PVs',
        iocs => 1, pvs => 50000, time => 30,
        q => { pvs => 10000, time => 20 },
    },
    {   name => 'many-iocs',
        desc => 'client start, many IOCs',
        iocs => 100, pvs => 1000, time => 30,
        q => { iocs => 20, pvs => 500, time => 20 },
    },
    {   name => 'huge',
        desc => 'client start, 500k PVs',
        iocs => 10, pvs => 50000, time => 90,
        q => { iocs => 5, pvs => 20000, time => 40 },
    },
    {   name => 'slow-iocs',
        desc => 'client start, IOCs reply after 250ms',
        iocs => 10, pvs => 1000, time => 30, ioc => '-d 250',
    },
    {   name => 'small-iocs',
        desc => 'client start, small IOCs: UDP queue of 8 datagrams served at 100/s, excess dropped',
        iocs => 20, pvs => 2000, time => 60, ioc => '-Q 8 -R 100',
        q => { iocs => 10, time => 40 },
    },
    {   name => 'missing',
        desc => 'steady state search load for nonexistent PVs',
        iocs => 1, pvs => 1000, missing => 20000, time => 300,
        load => [ 240, 300 ],
        q => { missing => 5000, time => 120, load => [ 90, 120 ] },
    },
    {   name => 'iocs-start-late',
        desc => 'IOCs start 40s after the client',
        iocs => 10, pvs => 5000, time => 90,
        ioc => '-e start:40:0-9',
        phases => [ [ 'after IOC start', 40, 0, 9 ] ],
        q => { pvs => 1000, time => 70 },
    },
    {   name => 'iocs-start-late-nobeacon',
        desc => 'as iocs-start-late, but the client does not see beacons',
        iocs => 10, pvs => 5000, time => 90,
        ioc => '-e start:40:0-9 -B',
        phases => [ [ 'after IOC start', 40, 0, 9 ] ],
        q => { pvs => 1000, time => 70 },
    },
    {   name => 'iocs-start-very-late',
        desc => 'IOCs start 400s (quick: 200s) after the client, beacons not seen',
        iocs => 10, pvs => 1000, time => 430,
        ioc => '-e start:400:0-9 -B',
        phases => [ [ 'after IOC start', 400, 0, 9 ] ],
        q => { time => 230, ioc => '-e start:200:0-9 -B',
               phases => [ [ 'after IOC start', 200, 0, 9 ] ] },
    },
    {   name => 'iocs-staggered',
        desc => 'IOC k starts at t=5+5k s',
        iocs => 20, pvs => 1000, time => 120,
        ioc => join(' ', map { '-e start:' . (5 + 5 * $_) . ":$_-$_" } 0 .. 19),
        phases => [ map { [ "IOC $_ start", 5 + 5 * $_, $_, $_ ] } 0 .. 19 ],
        summarize => 1,
    },
    (map {
        my ($label, $down, $time, $qdown, $qtime) = @$_;
        {   name => "ioc-reboot-$label",
            desc => "2 IOCs reboot at t=20s, down for ${down}s (quick: ${qdown}s)",
            iocs => 10, pvs => 5000, time => $time,
            ioc => "-e down:20:0-1:$down",
            phases => [ [ 'after IOC restart', 20 + $down, 0, 1 ] ],
            q => { pvs => 1000, time => $qtime, ioc => "-e down:20:0-1:$qdown",
                   phases => [ [ 'after IOC restart', 20 + $qdown, 0, 1 ] ] },
        }
    } ( [ 'short', 2, 50, 2, 40 ],
        [ 'medium', 20, 70, 20, 60 ],
        [ 'long', 120, 180, 60, 120 ] )),
);

if ($list) {
    printf "%-26s %s\n", $_->{name}, $_->{desc} for @scenarios;
    exit 0;
}

my %wanted = map { $_ => 1 } split /,/, $only;
my @run = grep { !$only || $wanted{$_->{name}} } @scenarios;
die "No such scenario: $only\n" unless @run;

# Locate executables
my $arch = $ENV{EPICS_HOST_ARCH} || '';
if (!$bindir) {
    for my $d ($Bin, "$Bin/O.$arch", glob("$Bin/O.*")) {
        if (-x "$d/searchBenchIoc" && -x "$d/searchBenchClient") {
            $bindir = $d;
            last;
        }
    }
}
die "Can't find searchBenchIoc / searchBenchClient, use --bindir\n"
    unless $bindir && -x "$bindir/searchBenchIoc";
my $top = "$Bin/../../../..";
my ($repeater) = grep { -x } ("$top/bin/$arch/caRepeater", glob("$top/bin/*/caRepeater"));
die "Can't find caRepeater\n" unless $repeater;

if ($keep) {
    mkdir $keep unless -d $keep;
}

# CA environment: loopback only
$ENV{EPICS_CA_SERVER_PORT} = $portBase;
$ENV{EPICS_CA_REPEATER_PORT} = $portBase + 1;
$ENV{EPICS_CA_ADDR_LIST} = '127.255.255.255';
$ENV{EPICS_CA_AUTO_ADDR_LIST} = 'NO';
$ENV{EPICS_CA_NAME_SERVERS} = '';
delete $ENV{EPICS_CA_MAX_SEARCH_PERIOD};

my $repPid = spawn('', $repeater);
sleep 0.5;

my @report;
for my $sc (@run) {
    my %p = %$sc;
    if ($quick && $sc->{q}) {
        %p = (%p, %{$sc->{q}});
    }
    $p{missing} ||= 0;
    $p{phases} ||= [ [ 'after client start', 0, 0, $p{iocs} - 1 ] ];
    $p{load} ||= [ 0, $p{time} ];

    my %res;
    for my $algo (@algos) {
        printf STDERR "== %s (%s) ...\n", $p{name}, $algo;
        $res{$algo} = runOne(\%p, $algo);
    }
    push @report, formatScenario(\%p, \%res);
    print $report[-1];
}

kill 'TERM', $repPid;
waitpid $repPid, 0;

if ($out) {
    open my $fh, '>', $out or die "Can't write $out: $!\n";
    print $fh "# CA search benchmark\n\n";
    print $fh "Algorithms: @algos", ($quick ? ' (quick mode)' : ''), "\n\n";
    print $fh @report;
    close $fh;
    print STDERR "Report written to $out\n";
}
exit 0;

sub spawn {
    my ($outFile, @cmd) = @_;
    my $pid = fork;
    die "fork: $!\n" unless defined $pid;
    if (!$pid) {
        if ($outFile) {
            open STDOUT, '>', $outFile or die "$outFile: $!\n";
        }
        else {
            open STDOUT, '>', '/dev/null';
        }
        open STDERR, '>', '/dev/null' unless $verbose;
        exec @cmd or die "exec @cmd: $!\n";
    }
    return $pid;
}

sub runOne {
    my ($p, $algo) = @_;
    my $tag = "$p->{name}-$algo";
    my $dir = $keep || ($ENV{TMPDIR} || '/tmp');
    my $iocOut = "$dir/$tag.ioc.txt";
    my $cliOut = "$dir/$tag.client.txt";

    local $ENV{EPICS_CA_SEARCH_ALGORITHM} = $algo;
    # the simulator's time base starts 1s after its start, with the client
    my @ioc = ("$bindir/searchBenchIoc", '-n', $p->{iocs}, '-p', $p->{pvs},
        '-o', 1, '-t', $p->{time} + 1, split(' ', $p->{ioc} || ''));
    my @cli = ("$bindir/searchBenchClient", '-i', $p->{iocs}, '-p', $p->{pvs},
        '-m', $p->{missing}, '-t', $p->{time}, split(' ', $p->{client} || ''));
    print STDERR "   @ioc\n   @cli\n" if $verbose;

    my $udpErrors = udpRcvbufErrors();
    my $iocPid = spawn($iocOut, @ioc);
    sleep 1.0;    # let the simulated IOCs set up their sockets
    my $cliPid = spawn($cliOut, @cli);
    waitpid $cliPid, 0;
    my $cliStatus = $?;
    waitpid $iocPid, 0;

    my $r = parseRun($p, $iocOut, $cliOut);
    $r->{udpErrors} = udpRcvbufErrors() - $udpErrors;
    $r->{error} = "client exit status $cliStatus" if $cliStatus;
    unlink $iocOut, $cliOut unless $keep;
    return $r;
}

# system-wide count of UDP datagrams dropped by full receive buffers
sub udpRcvbufErrors {
    open my $f, '<', '/proc/net/snmp' or return 0;
    my @keys;
    while (<$f>) {
        next unless /^Udp: (.*)/;
        my @f = split ' ', $1;
        if (!@keys) { @keys = @f; next }
        my %v; @v{@keys} = @f;
        return $v{RcvbufErrors} || 0;
    }
    return 0;
}

sub parseRun {
    my ($p, $iocOut, $cliOut) = @_;
    my (@bins, %r);
    open my $c, '<', $cliOut or die "$cliOut: $!\n";
    while (<$c>) {
        if (/^BIN (\S+) (\d+) (\d+)/) { push @bins, [ $1, $2, $3 ] }
        elsif (/^ATTEMPTS (\d+) (\S+) (\d+)/) { $r{attempts} = $2 }
        elsif (/^CREATED (\S+)/) { $r{created} = $1 }
        elsif (/^RESULT (\d+) (\d+)/) { $r{connected} = $1; $r{expected} = $2 }
    }
    close $c;

    my (%rate, %stat);
    open my $i, '<', $iocOut or die "$iocOut: $!\n";
    while (<$i>) {
        if (/^RATE (\d+) (\d+) (\d+)/) { $rate{$1} = [ $2, $3 ] }
        elsif (/^STAT (\S+) (\d+)/) { $stat{$1} = $2 }
    }
    close $i;
    $r{stat} = \%stat;

    # search load seen by one IOC in the load window (names/s)
    my ($from, $to) = @{$p->{load}};
    my ($dg, $names) = (0, 0);
    for my $s ($from .. $to - 1) {
        next unless $rate{$s};
        $dg += $rate{$s}[0];
        $names += $rate{$s}[1];
    }
    $r{loadNames} = $names / ($to - $from);
    $r{loadDg} = $dg / ($to - $from);

    # connection latency per phase
    my @lat;
    for my $ph (@{$p->{phases}}) {
        my ($label, $start, $first, $last) = @$ph;
        my $n = ($last - $first + 1) * $p->{pvs};
        my ($cum, %t) = (0);
        for my $b (@bins) {
            next if $b->[0] < $start;
            $cum += $b->[1];
            for my $pct (50, 90, 100) {
                $t{$pct} //= $b->[0] + 0.1 - $start if $cum >= $n * $pct / 100;
            }
        }
        push @lat, { label => $label, %t };
    }
    $r{lat} = \@lat;
    return \%r;
}

sub fmtT {
    my $t = shift;
    return defined $t ? sprintf('%.1f', $t) : 'never';
}

sub formatScenario {
    my ($p, $res) = @_;
    my @a = grep { $res->{$_} } @algos;
    my $s = "\n### $p->{name}\n\n$p->{desc}";
    $s .= sprintf(" (%d IOCs x %d PVs%s, %ds)\n\n", $p->{iocs}, $p->{pvs},
        ($p->{missing} ? ", $p->{missing} missing" : ''), $p->{time});
    $s .= '| Metric | ' . join(' | ', @a) . " |\n";
    $s .= '|---|' . join('|', map {'---:'} @a) . "|\n";
    my $row = sub {
        my ($label, $f) = @_;
        $s .= "| $label | " . join(' | ', map { $f->($res->{$_}) } @a) . " |\n";
    };

    my $phases = $p->{phases};
    if ($p->{summarize}) {
        # mean and worst over all phases
        for my $pct (50, 90, 100) {
            $row->("t$pct after start, mean / worst (s)", sub {
                my @v = map { $_->{$pct} } @{$_[0]{lat}};
                return 'never' if grep { !defined } @v;
                my $sum = 0; $sum += $_ for @v;
                my ($max) = sort { $b <=> $a } @v;
                sprintf('%.1f / %.1f', $sum / @v, $max);
            });
        }
    }
    else {
        for my $k (0 .. $#$phases) {
            for my $pct (50, 90, 100) {
                $row->("t$pct $phases->[$k][0] (s)",
                    sub { fmtT($_[0]{lat}[$k]{$pct}) });
            }
        }
    }
    $row->('connected at end', sub { "$_[0]{connected} / $_[0]{expected}" });
    $row->('channel creation by client (s)', sub { sprintf('%.1f', $_[0]{created} // 0) })
        if $p->{iocs} * $p->{pvs} + $p->{missing} >= 50000;
    $row->('search names/s' .
        ($p->{load}[0] ? " (t=$p->{load}[0]..$p->{load}[1]s)" : ''),
        sub { sprintf('%.0f', $_[0]{loadNames}) });
    $row->('search datagrams/s' .
        ($p->{load}[0] ? " (t=$p->{load}[0]..$p->{load}[1]s)" : ''),
        sub { sprintf('%.1f', $_[0]{loadDg}) });
    $row->('search names sent (total)', sub { $_[0]{stat}{names} // '?' });
    if ($p->{ioc} && $p->{ioc} =~ /-Q/) {
        $row->('datagrams dropped, all IOCs', sub { $_[0]{stat}{dropped} // '?' });
    }
    $row->('UDP datagrams lost in receive buffers', sub { $_[0]{udpErrors} });
    if ($p->{missing}) {
        $row->('search attempts per missing PV', sub { $_[0]{attempts} // '?' });
    }
    for my $a (@a) {
        $s .= "\n**$a: $res->{$a}{error}**\n" if $res->{$a}{error};
    }
    return $s;
}
