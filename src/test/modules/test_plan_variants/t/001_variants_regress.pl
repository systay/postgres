# Copyright (c) 2026, PostgreSQL Global Development Group

# Run the core regression tests with every top-level SELECT also executed
# under all its plan variants, and fail if two variants of the same query
# return different results.

use strict;
use warnings FATAL => 'all';
use Cwd qw(abs_path);
use File::Basename qw(dirname);

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# The seed picks which variants are sampled for queries with more than
# max_candidates of them. Print it so a failing run can be replayed.
my $seed = $ENV{PG_TEST_PLAN_VARIANTS_SEED} // 0;
note "test_plan_variants.seed = $seed";

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init();
$node->append_conf('postgresql.conf', <<EOM);
shared_preload_libraries='test_plan_variants'
wal_level=replica
test_plan_variants.check=on
test_plan_variants.max_candidates=20
test_plan_variants.variant_timeout=2000
test_plan_variants.seed=$seed
EOM
$node->start;

my $srcdir = abs_path("../../../..");

# --dlpath is needed to be able to find the location of regress.so
# and any libraries the regression tests require.
my $dlpath = dirname($ENV{REGRESS_SHLIB});

# --outputdir points to the path where to place the output files.
my $outputdir = $PostgreSQL::Test::Utils::tmp_check;

# --inputdir points to the path of the input files.
my $inputdir = "$srcdir/src/test/regress";

my $rc =
  system($ENV{PG_REGRESS} . " "
	  . "--bindir= "
	  . "--dlpath=\"$dlpath\" "
	  . "--host="
	  . $node->host . " "
	  . "--port="
	  . $node->port . " "
	  . "--schedule=$srcdir/src/test/regress/parallel_schedule "
	  . "--max-concurrent-tests=20 "
	  . "--inputdir=\"$inputdir\" "
	  . "--outputdir=\"$outputdir\"");

if ($rc != 0)
{
	my $diffs = "$outputdir/regression.diffs";
	if (-e $diffs)
	{
		print "=== dumping $diffs ===\n";
		print slurp_file($diffs);
		print "=== EOF ===\n";
	}
}

# The checker must not change anything the client sees.
is($rc, 0, 'regression tests pass with the checker loaded');

# Stop the server so every backend has logged its summary.
$node->stop;

my $log = slurp_file($node->logfile);

# Each finding is a LOG line followed by a DETAIL line and its continuation
# lines, which have no prefix.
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

# Sum the per-backend summaries.
my %total;
while ($log =~ /plan_variants: summary (.*)$/mg)
{
	for my $pair (split / /, $1)
	{
		my ($k, $v) = split /=/, $pair;
		$total{$k} += $v;
	}
}
note join(' ', map { "$_=$total{$_}" } sort keys %total);
for my $category (sort keys %findings)
{
	note scalar(@{ $findings{$category} }) . " $category findings";
}

# Known differences between plans, not yet fixed in the server. Each entry
# is the regression test and a fragment of the query text.
my @known = (

	# point_inside() counts the point (NaN,NaN) as inside the polygon, but
	# the GiST index never reaches that check: its bounding-box test fails.
	{
		test => 'create_index',
		query => q{f1 <@ polygon '(0,0),(0,100),(100,100),(50,50),(100,0),(0,0)'}
	},);

sub is_known
{
	my ($text) = @_;
	for my $k (@known)
	{
		return 1
		  if $text =~ /test: pg_regress\/\Q$k->{test}\E\n/
		  && index($text, $k->{query}) >= 0;
	}
	return 0;
}

# Wrong results, and advice that does not reproduce its own plan, are bugs.
for my $category ('mismatch', 'roundtrip', 'checker-error')
{
	my @f = grep { !is_known($_) } @{ $findings{$category} // [] };
	my $nknown = @{ $findings{$category} // [] } - @f;
	note "$nknown known $category findings ignored" if $nknown;
	is(scalar(@f), 0, "no $category findings")
	  or diag join("\n\n", @f);
}

# A checker that silently stops checking would pass the tests above, so
# require that it checked a meaningful number of queries. These floors are
# deliberately low until a CI run measures the real numbers.
cmp_ok($total{checked} // 0, '>=', 100, 'checked enough queries');
cmp_ok(
	$total{variants_executed} // 0,
	'>=',
	2 * ($total{checked} // 0),
	'executed at least two variants per checked query');

done_testing();
