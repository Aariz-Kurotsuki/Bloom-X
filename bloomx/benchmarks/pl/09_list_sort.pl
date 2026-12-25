#!/usr/bin/perl
# 09_list_sort — sort 200,000 LCG pseudo-random ints with the built-in sort
use strict; use warnings;
my $n = 200000;
my @lst;
my $x = 42;
my $i = 0;
while ($i < $n) {
    $x = ($x * 48271) % 2147483647;
    push @lst, $x;
    $i++;
}
@lst = sort { $a <=> $b } @lst;
my $acc = 0;
$i = 0;
while ($i < $n) {
    $acc = ($acc + $lst[$i] * ($i % 7 + 1)) % 1000000007;
    $i++;
}
print "$acc\n";
