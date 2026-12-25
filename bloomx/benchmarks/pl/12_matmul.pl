#!/usr/bin/perl
# 12_matmul — 100x100 matrix multiply with half-integer valued floats
use strict; use warnings;
my $n = 100;
my (@A, @B);
my $i = 0;
while ($i < $n) {
    my (@ra, @rb);
    my $j = 0;
    while ($j < $n) {
        push @ra, (($i * 7 + $j * 3) % 10) * 0.5;
        push @rb, (($i * 5 + $j * 2) % 10) * 0.5;
        $j++;
    }
    push @A, \@ra;
    push @B, \@rb;
    $i++;
}
my @C;
$i = 0;
while ($i < $n) {
    my @row;
    my $Ai = $A[$i];
    my $j = 0;
    while ($j < $n) {
        my $s = 0.0;
        my $k = 0;
        while ($k < $n) {
            $s = $s + $Ai->[$k] * $B[$k][$j];
            $k++;
        }
        push @row, $s;
        $j++;
    }
    push @C, \@row;
    $i++;
}
print int($C[0][0] * 2), " ", int($C[1][12] * 2), " ", int($C[$n - 1][$n - 1] * 2), "\n";
