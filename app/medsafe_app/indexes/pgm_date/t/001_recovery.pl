# WAL replay (streaming standby), crash recovery and clean restart.
#
# wal_consistency_checking = 'generic' makes every replayed generic WAL
# record (inserts, VACUUM) compare the replayed page with a full-page image,
# so a page change that bypassed WAL would be reported by the replaying server.
#
# Set PGM_STAGE to a DESTDIR install root when the extension is not installed
# into the server's own directories.
use strict;
use warnings FATAL => 'all';
use PostgreSQL::Test::Cluster;
use PostgreSQL::Test::Utils;
use Test::More;

# logging_collector off: the PGDG sample config enables it, which would hide
# the server log from the checks at the end of this test.
my $conf = "wal_consistency_checking = 'generic'\nlogging_collector = off\n";
if (my $stage = $ENV{PGM_STAGE})
{
	$conf .= "extension_control_path = '$stage/usr/pgsql-18/share:\$system'\n"
	  . "dynamic_library_path = '$stage/usr/pgsql-18/lib:\$libdir'\n";
}

my @preds = (
	"d = '2026-10-30'",
	"d = '2020-02-29'",
	"d BETWEEN '2019-01-01' AND '2019-12-31'",
	"d < '2000-01-01'",
	"d >= '2030-01-01'",
	"d > '2017-01-01' AND d < '2017-01-10'",
	"d = 'infinity'",
);

# Row ids of every predicate under one plan type, as one comparable string.
sub results
{
	my ($node, $table, $mode) = @_;
	my %set = (
		seq => 'enable_seqscan=on, enable_indexscan=off, enable_bitmapscan=off',
		index => 'enable_seqscan=off, enable_indexscan=on, enable_bitmapscan=off',
		bitmap => 'enable_seqscan=off, enable_indexscan=off, enable_bitmapscan=on');
	my $sql = '';
	for my $s (split /, /, $set{$mode}) { $sql .= "SET $s;\n"; }
	for my $p (@preds)
	{
		$sql .= "SELECT count(*) || ':' || coalesce(md5(string_agg(id::text, ',' ORDER BY id)), '-') "
		  . "FROM $table WHERE $p;\n";
		$sql .= "EXPLAIN (COSTS OFF) SELECT id FROM $table WHERE $p;\n" if $mode ne 'seq';
	}
	my $out = $node->safe_psql('postgres', $sql);
	if ($mode ne 'seq')
	{
		my $uses = () = $out =~ /Index Scan (using|on) ${table}_pgm/g;
		is($uses, scalar @preds, "$table: every $mode query uses the pgm index");
		$out = join("\n", grep { /^\d+:/ } split /\n/, $out);
	}
	return $out;
}

sub check_all
{
	my ($node, $table, $label) = @_;
	my $seq = results($node, $table, 'seq');
	is(results($node, $table, 'index'), $seq, "$label: $table index scan = seq scan");
	is(results($node, $table, 'bitmap'), $seq, "$label: $table bitmap scan = seq scan");
	return $seq;
}

my $workload_build = q{
	CREATE INDEX r_pgm ON r USING pgm (d) WITH (epsilon = 32);
	INSERT INTO r SELECT 100000 + i, DATE '2030-01-01' + i % 50 FROM generate_series(1, 3000) i;
	UPDATE r SET d = d + 1 WHERE id % 97 = 0;
	DELETE FROM r WHERE id % 13 = 0;
	VACUUM r;
	INSERT INTO r SELECT 200000 + i, '2026-10-30' FROM generate_series(1, 1000) i;
	CREATE UNLOGGED TABLE u (id int, d date);
	INSERT INTO u SELECT i, DATE '2020-01-01' + i % 100 FROM generate_series(1, 2000) i;
	CREATE INDEX u_pgm ON u USING pgm (d);
	INSERT INTO u VALUES (9999, '2020-02-29');
};

my $primary = PostgreSQL::Test::Cluster->new('primary');
$primary->init(allows_streaming => 1);
$primary->append_conf('postgresql.conf', $conf);
$primary->start;
$primary->safe_psql('postgres', q{
	CREATE EXTENSION pgm_date;
	CREATE TABLE r (id int, d date) WITH (autovacuum_enabled = off);
	INSERT INTO r SELECT i, DATE '2017-01-01' + (i * 7919) % 3600 FROM generate_series(1, 40000) i;
	INSERT INTO r SELECT 40000 + i, '2026-10-30' FROM generate_series(1, 2000) i;
	INSERT INTO r SELECT 50000 + i, DATE '1960-01-01' + i * 30 FROM generate_series(1, 400) i;
	INSERT INTO r VALUES (60000, 'infinity'), (60001, NULL);
});

$primary->backup('bk');
my $standby = PostgreSQL::Test::Cluster->new('standby');
$standby->init_from_backup($primary, 'bk', has_streaming => 1);
$standby->append_conf('postgresql.conf', $conf);
$standby->start;

# Index build, delta inserts, updates, deletes and VACUUM on the primary,
# then replayed by the standby.
$primary->safe_psql('postgres', $workload_build);
$primary->wait_for_replay_catchup($standby);

my $p_res = check_all($primary, 'r', 'primary');
my $s_res = check_all($standby, 'r', 'standby');
is($s_res, $p_res, 'standby returns the same rows as the primary');
cmp_ok($standby->safe_psql('postgres', "SELECT delta_entries FROM pgm_index_stats('r_pgm')"),
	'>', 680, 'delta spans several pages');

# Crash recovery: everything after the checkpoint must be replayed.
$primary->safe_psql('postgres', q{
	CHECKPOINT;
	INSERT INTO r SELECT 300000 + i, DATE '2019-06-01' + i % 30 FROM generate_series(1, 2000) i;
	DELETE FROM r WHERE d = '2020-02-29';
	VACUUM r;
	INSERT INTO r SELECT 400000 + i, '2020-02-29' FROM generate_series(1, 500) i;
	REINDEX INDEX r_pgm;
	INSERT INTO r SELECT 500000 + i, '2030-01-15' FROM generate_series(1, 700) i;
	INSERT INTO u VALUES (10000, '2020-03-01');
});
my $before_crash = check_all($primary, 'r', 'before crash');
$primary->stop('immediate');
$primary->start;
is(check_all($primary, 'r', 'after crash'), $before_crash, 'crash recovery preserves results');
is($primary->safe_psql('postgres', 'SELECT count(*) FROM u'), '0', 'unlogged table reset after crash');
$primary->safe_psql('postgres', "INSERT INTO u VALUES (1, '2020-02-29')");
check_all($primary, 'u', 'unlogged after crash');

# Clean restart, then a fresh backend (each safe_psql is a new session).
$primary->restart;
is(check_all($primary, 'r', 'after restart'), $before_crash, 'restart preserves results');

$primary->wait_for_replay_catchup($standby);
is(check_all($standby, 'r', 'standby after crash'), $before_crash, 'standby caught up');

for my $node ($primary, $standby)
{
	my $log = slurp_file($node->logfile);
	unlike($log, qr/inconsistent page found/, $node->name . ': no WAL consistency failures');
	unlike($log, qr/PANIC|TRAP:|server process .* was terminated by signal/,
		$node->name . ': no crashes');
}

$standby->stop;
$primary->stop;
done_testing();
