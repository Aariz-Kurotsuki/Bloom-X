#!/usr/bin/perl
# 03_fib — recursive fibonacci(30)
use strict; use warnings;
sub fib { my ($n) = @_; return $n if $n < 2; return fib($n - 1) + fib($n - 2); }
print fib(30), "\n";
