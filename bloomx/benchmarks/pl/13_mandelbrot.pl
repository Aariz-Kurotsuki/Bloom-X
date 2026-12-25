#!/usr/bin/perl
# 13_mandelbrot — 300x200 grid, 100 max iterations; sums iteration counts
use strict; use warnings;
my ($w, $h, $maxit) = (300, 200, 100);
my $total = 0;
my $y = 0;
while ($y < $h) {
    my $ci = 2.0 * $y / $h - 1.0;
    my $x = 0;
    while ($x < $w) {
        my $cr = 2.5 * $x / $w - 2.0;
        my ($zr, $zi, $k) = (0.0, 0.0, 0);
        while ($k < $maxit) {
            my $tr = $zr * $zr - $zi * $zi + $cr;
            $zi = 2.0 * $zr * $zi + $ci;
            $zr = $tr;
            last if $zr * $zr + $zi * $zi > 4.0;
            $k++;
        }
        $total += $k;
        $x++;
    }
    $y++;
}
print "$total\n";
