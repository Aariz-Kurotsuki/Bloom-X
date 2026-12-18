#!/usr/bin/perl
# 11_map_ops — 100,000 string-key inserts and lookups in a hash
use strict; use warnings;
my $n = 100000;
my %m;
my $i = 0;
while ($i < $n) { $m{"k" . $i} = $i * 2; $i++; }
my $acc = 0;
$i = 0;
while ($i < $n) { $acc += $m{"k" . $i}; $i++; }
print scalar(keys %m), " $acc\n";
