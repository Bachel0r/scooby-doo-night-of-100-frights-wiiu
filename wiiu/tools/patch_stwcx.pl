#!/usr/bin/perl
# Post-link step: puts "dcbst rA,rB" directly before every stwcx. in the linked ELF.
#
# Precaution for a suspected Espresso multicore problem (reservations of a line that is dirty in the
# core's own L1); NOT confirmed by a source. The compiler (-mcpu=750, a single-core CPU) and the
# prebuilt libstdc++ never emit it. The boot log prints coreinit's own OSCompareAndSwapAtomic
# ("atomics:" lines) to compare with. Each stwcx. becomes a branch to a pad (WiiUStwcxPads,
# native_fatal_services.cpp): dcbst; stwcx.; branch back.
use strict; use warnings;
my $path = shift or die "usage: patch_stwcx.pl file.elf\n";
open(my $f, '+<:raw', $path) or die "$path: $!\n";
my $d; { local $/; $d = <$f>; }
die "not a big-endian ELF32\n" unless substr($d, 0, 6) eq "\x7fELF\x01\x02";
my $shoff = unpack('N', substr($d, 32, 4));
my ($shsize, $shnum, $shstr) = unpack('nnn', substr($d, 46, 6));
my @sh = map { [unpack('N10', substr($d, $shoff + $_ * $shsize, 40))] } 0 .. $shnum - 1;
my $name = sub { my ($tab, $o) = @_; my $b = $sh[$tab][4] + $o; substr($d, $b, index($d, "\0", $b) - $b) };
my ($text) = grep { $name->($shstr, $_->[0]) eq '.text' } @sh;
my ($sym) = grep { $_->[1] == 2 } @sh;
die "no .text or symbols\n" unless $text && $sym;
my ($addr, $off, $size) = @$text[3, 4, 5];
my ($pads, $end);
for (my $o = $sym->[4]; $o < $sym->[4] + $sym->[5]; $o += 16) {
    my ($n, $v) = unpack('NN', substr($d, $o, 8));
    next unless $n;
    my $s = $name->($sym->[6], $n);
    $pads = $v if $s eq 'WiiUStwcxPads';
    $end = $v if $s eq 'WiiUStwcxPadsEnd';
}
die "WiiUStwcxPads not found\n" unless $pads && $end;
my @w = unpack('N*', substr($d, $off, $size));
my $pad = ($pads - $addr) / 4;
my $limit = ($end - $addr) / 4;
my ($done, $odd) = (0, 0);
for my $i (0 .. $#w) {
    next if $i >= ($pads - $addr) / 4 && $i < $limit;
    next unless ($w[$i] & 0xFC0007FF) == 0x7C00012D;
    my $ab = $w[$i] & 0x001FF800;
    my $found = 0;
    for my $k (1 .. 24) { last if $k > $i; if (($w[$i - $k] & 0xFC1FFFFE) == (0x7C000028 | $ab)) { $found = 1; last; } }
    if (!$found) { ++$odd; next; }   # not an atomic sequence we understand: leave it
    die "WiiUStwcxPads is full\n" if $pad + 3 > $limit;
    my $site = $w[$i];
    $w[$i] = 0x48000000 | ((($pad - $i) * 4) & 0x03FFFFFC);
    $w[$pad] = 0x7C00006C | $ab;
    $w[$pad + 1] = $site;
    $w[$pad + 2] = 0x48000000 | ((($i + 1 - $pad - 2) * 4) & 0x03FFFFFC);
    $pad += 3; ++$done;
}
substr($d, $off, $size) = pack('N*', @w);
seek($f, 0, 0); print $f $d; close($f) or die "$path: $!\n";
print "patch_stwcx: $done stwcx. given a dcbst, $odd left alone\n";
