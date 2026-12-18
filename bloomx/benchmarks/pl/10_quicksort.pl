#!/usr/bin/perl
# 10_quicksort — in-language quicksort (Hoare partition) of 20,000 LCG ints
use strict; use warnings;
my $n = 20000;
our @arr;
my $x = 42;
my $i = 0;
while ($i < $n) {
    $x = ($x * 48271) % 2147483647;
    push @arr, $x;
    $i++;
}

sub qsort {
    my ($lo, $hi) = @_;
    return if $lo >= $hi;
    my $pivot = $arr[int(($lo + $hi) / 2)];
    my ($i, $j) = ($lo, $hi);
    while ($i <= $j) {
        $i++ while $arr[$i] < $pivot;
        $j-- while $arr[$j] > $pivot;
        if ($i <= $j) {
            my $t = $arr[$i]; $arr[$i] = $arr[$j]; $arr[$j] = $t;
            $i++; $j--;
        }
    }
    qsort($lo, $j) if $lo < $j;
    qsort($i, $hi) if $i < $hi;
}

qsort(0, $n - 1);

my $acc = 0;
$i = 0;
while ($i < $n) {
    $acc = ($acc + $arr[$i] * ($i % 7 + 1)) % 1000000007;
    $i++;
}
print "$acc\n";
