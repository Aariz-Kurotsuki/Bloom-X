#!/usr/bin/perl
# 14_json — build 10,000 JSON objects, parse, stringify, re-parse, checksum
use strict; use warnings;
use JSON::PP ();
my $n = 10000;
my @parts;
my $i = 0;
while ($i < $n) {
    push @parts, '{"id":' . $i . ',"ok":true,"tags":["alpha","beta"],"score":' . ($i * 1.5) . '}';
    $i++;
}
my $text = "[" . join(",", @parts) . "]";
my $doc = JSON::PP->new->decode($text);
my $out = JSON::PP->new->canonical->encode($doc);
my $doc2 = JSON::PP->new->decode($out);
my ($sum_ids, $sum_scores) = (0, 0.0);
$i = 0;
while ($i < $n) {
    my $item = $doc2->[$i];
    $sum_ids += $item->{id};
    $sum_scores += $item->{score};
    $i++;
}
print scalar(@$doc), " ", scalar(@$doc2), " $sum_ids ", int($sum_scores * 2.0), "\n";
