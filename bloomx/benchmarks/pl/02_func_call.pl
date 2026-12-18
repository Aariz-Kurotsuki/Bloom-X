#!/usr/bin/perl
# 02_func_call — 5M calls to a small function
use strict; use warnings;
sub step { my ($x) = @_; return $x * 3 + 1; }
my $n = 5000000;
my ($i, $acc) = (0, 0);
while ($i < $n) {
    $acc = ($acc + step($i)) % 1000000007;
    $i++;
}
print "$acc\n";
