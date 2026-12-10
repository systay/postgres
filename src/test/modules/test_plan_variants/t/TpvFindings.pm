# Copyright (c) 2026, PostgreSQL Global Development Group

# Read what test_plan_variants' checker logged and turn it into tests.

package TpvFindings;

use strict;
use warnings FATAL => 'all';

use Exporter 'import';
use Test::More;

our @EXPORT = qw(check_findings);

# Check the server log of a run with test_plan_variants.check on: fail on
# every mismatch, roundtrip and checker-error finding not matched by an
# entry of @$known, a hash of the regression test's name and a fragment of
# the query text.  Returns the sums of the per-backend summaries, which
# exist only once every backend has exited.
sub check_findings
{
	my ($log, $known) = @_;

	# Each finding is a LOG line followed by a DETAIL line and its
	# continuation lines, which have no prefix.
	my %findings;
	my @lines = split /\n/, $log;
	for (my $i = 0; $i < @lines; $i++)
	{
		next unless $lines[$i] =~ /plan_variants: ([a-z-]+)$/;
		my $category = $1;
		my $text = $lines[$i];
		while ($i + 1 < @lines
			&& ($lines[ $i + 1 ] !~ /^\d{4}-\d\d-\d\d /
				|| $lines[ $i + 1 ] =~ / DETAIL:  /))
		{
			$text .= "\n" . $lines[ ++$i ];
		}
		push @{ $findings{$category} }, $text;
	}

	my %total;
	while ($log =~ /plan_variants: summary (.*)$/mg)
	{
		for my $pair (split / /, $1)
		{
			my ($k, $v) = split /=/, $pair;
			$total{$k} += $v;
		}
	}
	diag join(' ', map { "$_=$total{$_}" } sort keys %total);
	for my $category (sort keys %findings)
	{
		note scalar(@{ $findings{$category} }) . " $category findings";
	}

	my $is_known = sub {
		my ($text) = @_;
		for my $k (@$known)
		{
			return 1
			  if $text =~ /test: pg_regress\/\Q$k->{test}\E\n/
			  && index($text, $k->{query}) >= 0;
		}
		return 0;
	};

	# Wrong results, and advice that does not reproduce its own plan, are
	# bugs.
	for my $category ('mismatch', 'roundtrip', 'checker-error')
	{
		my @f = grep { !$is_known->($_) } @{ $findings{$category} // [] };
		my $nknown = @{ $findings{$category} // [] } - @f;
		note "$nknown known $category findings ignored" if $nknown;
		is(scalar(@f), 0, "no $category findings")
		  or diag join("\n\n", @f);
	}

	return %total;
}

1;
