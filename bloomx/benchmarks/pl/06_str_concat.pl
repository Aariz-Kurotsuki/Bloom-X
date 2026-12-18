#!/usr/bin/perl
# 06_str_concat — build a string by repeated concatenation (30,000 appends)
use strict; use warnings;
my $n = 30000;
my $s = "";
my $piece = "ab";
my $i = 0;
while ($i < $n) { $s = $s . $piece; $i++; }
print length($s), "\n";
