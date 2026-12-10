# Copyright (c) 2026, PostgreSQL Global Development Group

# Run queries shaped after TPC-H over small, dirty data with every query
# also executed under all its plan variants, and fail if two variants of
# the same query return different results.  The queries run twice: with
# the default min_eager_agg_group_size, and with 0, which lets eager
# aggregation consider a partial aggregate below every join, so the
# variants see more places to put one.

use strict;
use warnings FATAL => 'all';
use Cwd qw(abs_path);
use FindBin;
use lib $FindBin::RealBin;

use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;
use TpvFindings;

my $seed = $ENV{PG_TEST_PLAN_VARIANTS_SEED} // 0;
note "test_plan_variants.seed = $seed";

my $node = PostgreSQL::Test::Cluster->new('main');
$node->init();
$node->append_conf('postgresql.conf', <<EOM);
shared_preload_libraries='test_plan_variants'
test_plan_variants.check=on
test_plan_variants.max_candidates=20
test_plan_variants.variant_timeout=2000
test_plan_variants.seed=$seed
EOM
$node->start;

my $moddir = abs_path("$FindBin::RealBin/..");
my $outputdir = $PostgreSQL::Test::Utils::tmp_check;

# Run the given tests from this module's sql directory against the
# regression_tpch database, which the first run creates.
sub run_regress
{
	my ($name, $pgoptions, $use_existing, @tests) = @_;
	my $out = "$outputdir/$name";
	mkdir $out;
	local $ENV{PGOPTIONS} = $pgoptions;
	my $rc =
	  system($ENV{PG_REGRESS} . " "
		  . "--bindir= "
		  . "--host="
		  . $node->host . " "
		  . "--port="
		  . $node->port . " "
		  . "--dbname=regression_tpch "
		  . ($use_existing ? "--use-existing " : "")
		  . "--inputdir=\"$moddir\" "
		  . "--expecteddir=\"$moddir\" "
		  . "--outputdir=\"$out\" "
		  . join(' ', @tests));
	if ($rc != 0 && -e "$out/regression.diffs")
	{
		print "=== dumping $out/regression.diffs ===\n";
		print slurp_file("$out/regression.diffs");
		print "=== EOF ===\n";
	}
	is($rc, 0, "$name: results as expected with the checker loaded");
}

run_regress('default', '', 0, 'tpch_setup', 'tpch_queries');
run_regress('eager_everywhere', '-c min_eager_agg_group_size=0',
	1, 'tpch_queries');

# Stop the server so every backend has logged its summary.
$node->stop;

my %total = check_findings(slurp_file($node->logfile), []);

# The point of these queries is eager aggregation: make sure the variants
# reach it.
cmp_ok($total{checked} // 0, '>=', 20, 'checked enough queries');
cmp_ok($total{queries_eager_agg} // 0,
	'>=', 1, 'some variants place a partial aggregate below a join');

done_testing();
