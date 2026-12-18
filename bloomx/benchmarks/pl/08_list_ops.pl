#!/usr/bin/perl
# 08_list_ops — 800K list.push then 800K list.pop
use strict; use warnings;
my $n = 800000;
my @lst;
my $i = 0;
while ($i < $n) { push @lst, $i; $i++; }
my $tot = 0;
$i = 0;
while ($i < $n) { $tot += pop @lst; $i++; }
print "$tot ", scalar(@lst), "\n";
