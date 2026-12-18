#!/usr/bin/perl
# 05_sieve — sieve of Eratosthenes up to 800,000
use strict; use warnings;
my $n = 800000;
my @flags = (1) x ($n + 1);
my $i = 0;
while ($i <= $n) { $flags[$i] = 1; $i++; }
$i = 2;
my $count = 0;
while ($i <= $n) {
    if ($flags[$i]) {
        $count++;
        my $j = $i * $i;
        while ($j <= $n) { $flags[$j] = 0; $j += $i; }
    }
    $i++;
}
print "$count\n";
