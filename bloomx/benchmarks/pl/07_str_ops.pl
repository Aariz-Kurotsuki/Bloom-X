#!/usr/bin/perl
# 07_str_ops — 200,000 x (str.replace + str.has)
use strict; use warnings;
my $n = 200000;
my $t = "hello world bloomx";
my $hits = 0;
my $i = 0;
while ($i < $n) {
    my $tmp = $t;
    $tmp =~ s/world/earth/;
    $hits++ if index($tmp, "earth") >= 0;
    $i++;
}
print "$hits\n";
