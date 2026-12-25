#!/usr/bin/perl
# 15_dispatch — 1,000,000 indirect calls through a hash of functions
use strict; use warnings;
sub f0 { return $_[0] + 1; }
sub f1 { return $_[0] * 2; }
sub f2 { return $_[0] + 7; }
my %table = ( a => \&f0, b => \&f1, c => \&f2 );
my $keys = "abc";
my $n = 1000000;
my $acc = 1;
my $i = 0;
while ($i < $n) {
    my $fn = $table{substr($keys, $i % 3, 1)};
    $acc = $fn->($acc % 1009) % 1000003;
    $i++;
}
print "$acc\n";
