#!/usr/bin/perl
# 01_loop_sum — 10M iterations of integer arithmetic in a while loop
use strict; use warnings;
my $n = 10000000;
my ($i, $acc) = (0, 0);
while ($i < $n) {
    $acc = $acc + $i * 2;
    $i++;
}
print "$acc\n";
