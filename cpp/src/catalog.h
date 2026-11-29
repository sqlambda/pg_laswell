#pragma once

// Observation: everything the planner measures, gathered from the catalog.
//
// This is the only file that talks to a database on the planning path, and
// that is deliberate: planner.h is a pure function of (Spec, Observations), so
// plan determinism can be tested against a fixed struct with no server in the
// loop. Anything the planner needs must arrive through Observations.
//
// The JSON is built in SQL rather than in C++ -- one SELECT JSONB_BUILD_OBJECT
// per concern, one row, one column, parsed on arrival. It removes essentially
// all marshalling code, and it is pg_licht's dominant pattern for the same
// reason.

#include <algorithm>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "observations.h"
#include "planner_base.h"  // quote_identifier, and nothing that reaches pqxx
#include "session.h"

namespace pglaswell {

using json = nlohmann::json;


namespace detail {

// One statement, all the per-table structure and statistics the planner reads.
//
// size_estimate is relpages*8192 -- free, and only as fresh as estimated_from
// says. The measured size (pg_table_size) is NOT taken here: it opens the
// relation with AccessShareLock, so during a rewrite it queues behind the
// ALTER TABLE. Escalation to it is a separate, conditional call below, which
// keeps the lock hazard in one place with one reason.
inline const char* kTableObservationSql = R"SQL(
WITH target AS (
  SELECT c.oid, c.relname, c.relkind, c.relispartition, c.reltuples, c.relpages,
         c.reloptions, c.relowner, c.relacl,
         c.relrowsecurity, c.relforcerowsecurity, n.nspname
    FROM pg_class c
    JOIN pg_namespace n ON n.oid = c.relnamespace
   WHERE n.nspname = $1 AND c.relname = $2
)
SELECT COALESCE(
  (SELECT JSONB_BUILD_OBJECT(
     'exists', true,
     'kind', CASE t.relkind WHEN 'r' THEN 'table'
                            WHEN 'p' THEN 'partitioned_table'
                            WHEN 'm' THEN 'materialized_view'
                            WHEN 'v' THEN 'view'
                            ELSE t.relkind::text END,
     -- Only meaningful when 'kind' is view or materialized_view, and needed
     -- because replace_view must restore what CREATE OR REPLACE resets.
     'view_definition', CASE WHEN t.relkind IN ('v','m')
                             THEN PG_GET_VIEWDEF(t.oid, true) END,
     'reloptions', COALESCE(TO_JSONB(t.reloptions), '[]'::jsonb),
     'owner', PG_GET_USERBYID(t.relowner),
     'is_partition', t.relispartition,
     -- A partitioned table holds nothing itself: relpages is always 0 and
     -- reltuples is 0 until someone analyses the parent by hand. Its data is
     -- its leaves', and every decision made by size or rows -- plain against
     -- concurrent, an estimate, a warning about what a rewrite costs -- was
     -- being made about an empty table.
     'reltuples', CASE WHEN t.relkind = 'p'
                       THEN (SELECT COALESCE(SUM(GREATEST(lc.reltuples, 0)), 0)::bigint
                               FROM pg_partition_tree(t.oid) lt
                               JOIN pg_class lc ON lc.oid = lt.relid
                              WHERE lt.isleaf)
                       ELSE GREATEST(t.reltuples, 0)::bigint END,
     'size_estimate', CASE WHEN t.relkind = 'p'
                           THEN (SELECT COALESCE(SUM(lc.relpages::bigint), 0) * 8192
                                   FROM pg_partition_tree(t.oid) lt
                                   JOIN pg_class lc ON lc.oid = lt.relid
                                  WHERE lt.isleaf)
                           ELSE t.relpages::bigint * 8192 END,
     'estimated_from', (SELECT GREATEST(s.last_vacuum, s.last_autovacuum,
                                        s.last_analyze, s.last_autoanalyze)
                          FROM pg_stat_all_tables s WHERE s.relid = t.oid),
     -- How many of the relations that hold this table's rows have never been
     -- vacuumed or analysed: the table itself, or the leaves of a partitioned
     -- one. Their relpages is 0 or stale whatever they hold, so size_estimate
     -- says nothing of them; kUnanalysedSizeSql measures those and only those.
     'unanalysed_leaves', (SELECT COUNT(*)
                             FROM (SELECT t.oid AS relid
                                    WHERE t.relkind IN ('r', 'm')
                                   UNION ALL
                                   SELECT lt.relid
                                     FROM pg_partition_tree(t.oid) lt
                                     JOIN pg_class lc ON lc.oid = lt.relid
                                    WHERE t.relkind = 'p' AND lt.isleaf
                                      AND lc.relkind = 'r') leaf
                            WHERE NOT EXISTS (
                                    SELECT 1 FROM pg_stat_all_tables s
                                     WHERE s.relid = leaf.relid
                                       AND GREATEST(s.last_vacuum, s.last_autovacuum,
                                                    s.last_analyze, s.last_autoanalyze)
                                           IS NOT NULL)),
     'stats', (SELECT JSONB_BUILD_OBJECT(
                 'n_live_tup', s.n_live_tup, 'n_dead_tup', s.n_dead_tup,
                 'n_mod_since_analyze', s.n_mod_since_analyze,
                 'seq_scan', s.seq_scan, 'idx_scan', s.idx_scan,
                 'n_tup_ins', s.n_tup_ins, 'n_tup_upd', s.n_tup_upd,
                 'n_tup_del', s.n_tup_del)
                 FROM pg_stat_all_tables s WHERE s.relid = t.oid),
     'columns', COALESCE((SELECT JSONB_OBJECT_AGG(a.attname, JSONB_BUILD_OBJECT(
                   'type_oid', a.atttypid::bigint,
                   'type', format_type(a.atttypid, a.atttypmod),
                   'not_null', a.attnotnull,
                   -- pg_type.typtype: 'r' and 'm' are a range and a multirange,
                   -- the only things a period may be.
                   'type_kind', (SELECT ty.typtype::text FROM pg_type ty
                                  WHERE ty.oid = a.atttypid),
                   -- Whether GiST has a default operator class for exactly this
                   -- type: what a period key or a GiST exclusion constraint
                   -- needs of every ordinary column, and what btree_gist
                   -- supplies for integers, text, dates and the like.
                   'gist_opclass', EXISTS (
                      SELECT 1 FROM pg_opclass oc JOIN pg_am am ON am.oid = oc.opcmethod
                       WHERE am.amname = 'gist' AND oc.opcdefault
                         AND oc.opcintype = a.atttypid),
                   'has_default', a.atthasdef,
                   -- What a row-level INSERT is allowed to say about this
                   -- column. Measured (S21) on 18.6, all three refusals are
                   -- errors PostgreSQL raises at execution and the planner can
                   -- raise beforehand instead:
                   --
                   --   attidentity 'a'  GENERATED ALWAYS -- naming it is an
                   --                    error unless the statement carries
                   --                    OVERRIDING SYSTEM VALUE
                   --   attidentity 'd'  GENERATED BY DEFAULT -- naming it is
                   --                    allowed and leaves the sequence behind
                   --   attgenerated 's' STORED -- naming it is always an error
                   --
                   -- '' for an ordinary column, so the planner tests for the
                   -- letter rather than for presence.
                   'identity', a.attidentity::text,
                   'generated', a.attgenerated::text,
                   -- The sequence this column draws from, identity or serial,
                   -- schema-qualified. This is the one that decides a
                   -- correctness bug rather than an error message: inserting
                   -- explicit ids does NOT advance the sequence (S21 measured
                   -- last_value still unset after five explicit rows), so the
                   -- application's next insert fails with a duplicate key --
                   -- after the migration reported success. NULL when the column
                   -- owns no sequence.
                   'sequence', PG_GET_SERIAL_SEQUENCE(
                                 FORMAT('%I.%I', t.nspname, t.relname), a.attname)))
                   FROM pg_attribute a
                  WHERE a.attrelid = t.oid AND a.attnum > 0 AND NOT a.attisdropped),
                 '{}'::jsonb),
     'indexes', COALESCE((SELECT JSONB_OBJECT_AGG(ic.relname, JSONB_BUILD_OBJECT(
                   'is_valid', i.indisvalid,
                   'is_ready', i.indisready,
                   'is_unique', i.indisunique,
                   'is_primary', i.indisprimary,
                   'definition', pg_get_indexdef(i.indexrelid),
                   'method', am.amname,
                   'predicate', COALESCE(pg_get_expr(i.indpred, i.indrelid), ''),
                   -- Storage parameters as "name=value", exactly as written at
                   -- creation (pg_class.reloptions). Part of what makes two
                   -- indexes the same: an HNSW index with m = 16 is not the one
                   -- a spec asking for m = 32 describes.
                   'options', COALESCE(TO_JSONB(ic.reloptions), '[]'::jsonb),
                   -- Column names in index order. An expression column has
                   -- attnum 0 and cannot be named, so has_expressions marks the
                   -- index as one this tool must not reason about: comparing a
                   -- partial list would be worse than declining to compare.
                   'has_expressions', (0 = ANY(i.indkey)),
                   -- Renaming a constraint-backed index renames the CONSTRAINT
                   -- too (measured on 18.6: t_b_key -> t_b_renamed renamed the
                   -- UNIQUE constraint, and the same for a primary key). That
                   -- is a far larger change than adopting an index name, so
                   -- these are never renamed.
                   'constraint_backed', EXISTS (SELECT 1 FROM pg_constraint k
                                                 WHERE k.conindid = i.indexrelid),
                   -- COALESCE, because an index over an EXPRESSION has attnum
                   -- 0 for that position and the join drops it -- an index
                   -- entirely of expressions aggregates to SQL NULL. A null
                   -- here reaches a reader as json null, and value("columns",
                   -- json::array()) returns the null rather than the default,
                   -- so the very next get<std::string>() throws. Measured: a
                   -- backfill on a table carrying one expression index threw
                   -- type_error.302 out of the planner.
                   'columns', COALESCE((SELECT JSONB_AGG(a.attname ORDER BY k.ord)
                                 FROM unnest(i.indkey) WITH ORDINALITY AS k(attnum, ord)
                                 JOIN pg_attribute a ON a.attrelid = t.oid
                                                    AND a.attnum = k.attnum), '[]'::jsonb),
                   -- How many of indkey are KEY columns. The rest are INCLUDE
                   -- payload, which does not order or restrict anything, so an
                   -- index keyed the same with different payload is a different
                   -- index and must not be mistaken for an equivalent one.
                   'key_column_count', i.indnkeyatts,
                   -- Per-key-column sort order, as PostgreSQL stores it in
                   -- indoption: bit 0 is DESC, bit 1 is NULLS FIRST. Without
                   -- these, (a, b) and (a, b DESC) read as the same index --
                   -- and the equivalence check would have renamed one into the
                   -- other and called the spec satisfied.
                   'column_order', COALESCE((SELECT JSONB_AGG(
                                      CASE WHEN (o.opt & 1) = 1 THEN 'desc'
                                           ELSE 'asc' END ||
                                      CASE WHEN (o.opt & 2) = 2 THEN ' nulls first'
                                           ELSE ' nulls last' END
                                      ORDER BY o.ord)
                                     FROM unnest(i.indoption) WITH ORDINALITY AS o(opt, ord)
                                    WHERE o.ord <= i.indnkeyatts), '[]'::jsonb),
                   -- The operator class of each key column, named only when it
                   -- is NOT the type's default: a spec that says nothing means
                   -- the default, so recording the default everywhere would
                   -- make every ordinary index look opclass-bearing.
                   'column_opclasses', COALESCE((SELECT JSONB_AGG(
                                          CASE WHEN oc.opcdefault THEN ''
                                               ELSE oc.opcname END
                                          ORDER BY c.ord)
                                         FROM unnest(i.indclass) WITH ORDINALITY AS c(oid, ord)
                                         JOIN pg_opclass oc ON oc.oid = c.oid
                                        WHERE c.ord <= i.indnkeyatts), '[]'::jsonb),
                   -- Same reason: indkey[0] = 0 when the first key column is
                   -- an expression, which names no attribute. Empty string, not
                   -- null: readers treat "" as "no leading column I can name",
                   -- which is exactly the truth here.
                   'leading_column', COALESCE((SELECT a.attname FROM pg_attribute a
                                       WHERE a.attrelid = t.oid
                                         AND a.attnum = i.indkey[0]), '')))
                   FROM pg_index i
                   JOIN pg_class ic ON ic.oid = i.indexrelid
                   JOIN pg_am am ON am.oid = ic.relam
                  WHERE i.indrelid = t.oid),
                 '{}'::jsonb),
     -- Row-level security, its policies, and the table's own triggers.
     --
     -- relrowsecurity alone is not the whole answer: measured on 18.6, an
     -- owner BYPASSES RLS unless relforcerowsecurity is also set, and a
     -- superuser bypasses it whatever either flag says. Both are recorded so
     -- the planner can say which of those a reader is about to be fooled by.
     'row_security', JSONB_BUILD_OBJECT(
        'enabled', t.relrowsecurity, 'forced', t.relforcerowsecurity),
     'policies', COALESCE((
        SELECT JSONB_OBJECT_AGG(pol.polname, JSONB_BUILD_OBJECT(
                 'command', pol.polcmd::text,
                 'permissive', pol.polpermissive,
                 'roles', COALESCE((SELECT JSONB_AGG(PG_GET_USERBYID(r))
                                      FROM UNNEST(pol.polroles) AS r), '[]'::jsonb),
                 'using', PG_GET_EXPR(pol.polqual, pol.polrelid),
                 'check', PG_GET_EXPR(pol.polwithcheck, pol.polrelid)))
          FROM pg_policy pol WHERE pol.polrelid = t.oid), '{}'::jsonb),
     'triggers', COALESCE((
        SELECT JSONB_OBJECT_AGG(tg.tgname, JSONB_BUILD_OBJECT(
                 -- tgenabled: O origin, D disabled, R replica, A always.
                 'enabled', tg.tgenabled = 'O' OR tg.tgenabled = 'A',
                 'state', tg.tgenabled::text,
                 'definition', PG_GET_TRIGGERDEF(tg.oid)))
          FROM pg_trigger tg
         WHERE tg.tgrelid = t.oid AND NOT tg.tgisinternal), '{}'::jsonb),
     'grants', COALESCE(TO_JSONB(t.relacl::text[]), '[]'::jsonb),
     -- Foreign keys pointing AT this table, from elsewhere.
     --
     -- The table's own constraints say what it depends on; this says what
     -- depends on it, and only this can answer whether a DROP will be refused.
     -- Measured (S17): DROP TABLE names the inbound constraint and stops.
     'referenced_by', COALESCE((
        SELECT JSONB_AGG(k.conname || ' on ' || k.conrelid::regclass::text
                         ORDER BY k.conname)
          FROM pg_constraint k
         WHERE k.contype = 'f' AND k.confrelid = t.oid), '[]'::jsonb),
     -- Views that read this table, transitively, with everything a rebuild
     -- has to put back.
     --
     -- This is an OBSERVATION rather than an intent kind because PostgreSQL
     -- refuses any type change on a column a view reads -- measured on 18.6,
     -- text -> varchar(200) is refused even though it rewrites nothing -- so a
     -- planner that cannot see the stack cannot plan the change at all.
     --
     -- Every field beyond 'definition' exists because dropping and recreating
     -- loses it silently. Measured, all eight: comment, per-column comments,
     -- grants, COLUMN-level grants, reloptions (security_barrier /
     -- security_invoker), INSTEAD OF triggers, a materialized view's indexes,
     -- and the owner. The rebuild is the easy half; the restore is the work.
     --
     -- 'level' is the depth: drop highest first, recreate in reverse.
     'dependent_views', COALESCE((
        WITH RECURSIVE deps AS (
          SELECT DISTINCT r.ev_class AS oid, 1 AS level
            FROM pg_depend d
            JOIN pg_rewrite r ON r.oid = d.objid AND r.ev_class <> d.refobjid
           WHERE d.refobjid = t.oid AND d.classid = 'pg_rewrite'::regclass
          UNION ALL
          SELECT DISTINCT r.ev_class, deps.level + 1
            FROM deps
            JOIN pg_depend d ON d.refobjid = deps.oid
                            AND d.classid = 'pg_rewrite'::regclass
            JOIN pg_rewrite r ON r.oid = d.objid AND r.ev_class <> d.refobjid
           WHERE deps.level < 32   -- a cycle is impossible, but a bound is cheap
        ), ranked AS (
          SELECT oid, MAX(level) AS level FROM deps GROUP BY oid
        )
        SELECT JSONB_OBJECT_AGG(vn.nspname || '.' || vc.relname, JSONB_BUILD_OBJECT(
          -- Always schema-qualified and quoted. oid::regclass::text omits the
          -- schema when it is on search_path, which reads fine in psql and is
          -- wrong the moment the text is used to GENERATE DDL: the recreate
          -- would land wherever search_path pointed at execution time.
          'name', FORMAT('%I.%I', vn.nspname, vc.relname),
          'level', ranked.level,
          'kind', CASE vc.relkind WHEN 'm' THEN 'materialized' ELSE 'view' END,
          'definition', PG_GET_VIEWDEF(vc.oid, true),
          'owner', PG_GET_USERBYID(vc.relowner),
          'comment', OBJ_DESCRIPTION(vc.oid, 'pg_class'),
          'reloptions', COALESCE(TO_JSONB(vc.reloptions), '[]'::jsonb),
          -- Columns this view reads FROM THE TARGET TABLE. A view touching a
          -- column nobody is changing does not need rebuilding, and rebuilding
          -- it anyway would widen the blast radius for nothing.
          'uses_columns', COALESCE((
             SELECT JSONB_AGG(DISTINCT a.attname)
               FROM pg_depend dd
               JOIN pg_rewrite rr ON rr.oid = dd.objid AND rr.ev_class = vc.oid
               JOIN pg_attribute a ON a.attrelid = dd.refobjid
                                  AND a.attnum = dd.refobjsubid
              WHERE dd.refobjid = t.oid AND dd.refobjsubid > 0), '[]'::jsonb),
          -- Which OTHER dependent views this one reads directly.
          --
          -- Depth alone cannot answer "does this view come down with that
          -- one": two views can sit at the same level and be entirely
          -- unrelated, and rebuilding the innocent one widens the blast radius
          -- for nothing. The planner needs real edges to walk, so it gets them.
          'depends_on', COALESCE((
             SELECT JSONB_AGG(DISTINCT rn.nspname || '.' || rc.relname)
               FROM pg_depend dd
               JOIN pg_rewrite rr ON rr.oid = dd.objid AND rr.ev_class = vc.oid
               JOIN pg_class rc ON rc.oid = dd.refobjid
                                AND rc.relkind IN ('v', 'm')
               JOIN pg_namespace rn ON rn.oid = rc.relnamespace
              WHERE dd.refobjid <> vc.oid), '[]'::jsonb),
          'column_comments', COALESCE((
             SELECT JSONB_OBJECT_AGG(a.attname, col_description(vc.oid, a.attnum))
               FROM pg_attribute a
              WHERE a.attrelid = vc.oid AND a.attnum > 0 AND NOT a.attisdropped
                AND col_description(vc.oid, a.attnum) IS NOT NULL), '{}'::jsonb),
          'grants', COALESCE(TO_JSONB(vc.relacl::text[]), '[]'::jsonb),
          'column_grants', COALESCE((
             SELECT JSONB_AGG(DISTINCT JSONB_BUILD_OBJECT(
                      'column', a.attname, 'acl', a.attacl::text[]))
               FROM pg_attribute a
              WHERE a.attrelid = vc.oid AND a.attacl IS NOT NULL), '[]'::jsonb),
          'triggers', COALESCE((
             SELECT JSONB_AGG(PG_GET_TRIGGERDEF(tg.oid))
               FROM pg_trigger tg
              WHERE tg.tgrelid = vc.oid AND NOT tg.tgisinternal), '[]'::jsonb),
          'indexes', COALESCE((
             SELECT JSONB_AGG(PG_GET_INDEXDEF(ix.indexrelid))
               FROM pg_index ix WHERE ix.indrelid = vc.oid), '[]'::jsonb)))
          FROM ranked JOIN pg_class vc ON vc.oid = ranked.oid
               JOIN pg_namespace vn ON vn.oid = vc.relnamespace), '{}'::jsonb),
     -- Constraints, with what would break if one were dropped. PostgreSQL
     -- refuses to drop a unique constraint a foreign key depends on, and the
     -- dependency is visible beforehand through the shared index: refusing in
     -- the planner beats failing at execution.
     'constraints', COALESCE((SELECT JSONB_OBJECT_AGG(k.conname, JSONB_BUILD_OBJECT(
                       'type', k.contype::text,
                       -- A NOT VALID constraint left by an attempt that failed
                       -- at its VALIDATE is resumed there, not added again.
                       'validated', k.convalidated,
                       'has_index', k.conindid <> 0,
                       'index', CASE WHEN k.conindid <> 0
                                     THEN k.conindid::regclass::text END,
                       'references', CASE WHEN k.contype = 'f'
                                          THEN k.confrelid::regclass::text END,
                       'column', (SELECT a.attname FROM pg_attribute a
                                   WHERE a.attrelid = t.oid
                                     AND a.attnum = k.conkey[1]),
                       -- Every column, in key order. `column` above is only
                       -- conkey[1], which is enough for a single-column
                       -- constraint and silently wrong for a compound one: a
                       -- caller asking "does this key cover X" got the first
                       -- column and nothing else.
                       'columns', COALESCE((
                          SELECT JSONB_AGG(a.attname ORDER BY x.ord)
                            FROM UNNEST(k.conkey) WITH ORDINALITY AS x(attnum, ord)
                            JOIN pg_attribute a
                              ON a.attrelid = t.oid AND a.attnum = x.attnum),
                          '[]'::jsonb),
                       'depended_on_by', COALESCE((
                          SELECT JSONB_AGG(d.conname || ' on ' ||
                                           d.conrelid::regclass::text)
                            FROM pg_constraint d
                           WHERE d.contype = 'f' AND k.conindid <> 0
                             AND d.conindid = k.conindid
                             AND d.oid <> k.oid), '[]'::jsonb)))
                       FROM pg_constraint k WHERE k.conrelid = t.oid), '{}'::jsonb),
     'lock_waiters', (SELECT COUNT(*) FROM pg_locks l
                       WHERE l.relation = t.oid AND NOT l.granted),
     -- Direct partitions, in name order so a plan is stable across runs.
     -- CREATE INDEX CONCURRENTLY is refused on a partitioned parent, so the
     -- planner needs the children to build on each of them instead.
     'partitions', COALESCE((SELECT JSONB_AGG(pn.nspname || '.' || pc.relname
                                              ORDER BY pn.nspname, pc.relname)
                               FROM pg_inherits pi
                               JOIN pg_class pc ON pc.oid = pi.inhrelid
                               JOIN pg_namespace pn ON pn.oid = pc.relnamespace
                              WHERE pi.inhparent = t.oid), '[]'::jsonb),
     -- Each direct partition, with what a per-partition recipe has to know
     -- before it builds on one: whether it is itself partitioned (no
     -- CREATE INDEX CONCURRENTLY there either), and its indexes -- valid or
     -- not, which constraint each backs, and whether it is already attached to
     -- an index of the parent. That is what lets an interrupted recipe resume
     -- at the partition it stopped on.
     'partition_parts', COALESCE((
        SELECT JSONB_AGG(JSONB_BUILD_OBJECT(
                 'relation', pn.nspname || '.' || pc.relname,
                 'partitioned', pc.relkind = 'p',
                 'indexes', COALESCE((
                    SELECT JSONB_OBJECT_AGG(ic.relname, JSONB_BUILD_OBJECT(
                             'valid', ix.indisvalid,
                             'unique', ix.indisunique,
                             'constraint', (SELECT k.conname FROM pg_constraint k
                                             WHERE k.conindid = ix.indexrelid
                                               AND k.conrelid = pc.oid
                                               AND k.contype IN ('p', 'u') LIMIT 1),
                             'attached_to', (SELECT pic.relname
                                               FROM pg_inherits ii
                                               JOIN pg_class pic ON pic.oid = ii.inhparent
                                              WHERE ii.inhrelid = ix.indexrelid LIMIT 1),
                             -- What the index IS, in the terms the table's own
                             -- indexes are read in above, so that one comparison
                             -- (planner.h, compare_index) answers for both: a
                             -- partition that already has the index a recipe is
                             -- about to build is not given a second one.
                             -- Reported from the field: four indexes built
                             -- beside equal ones, one over 91.7 million rows.
                             --
                             -- All of it is catalog columns but the predicate.
                             -- pg_get_expr opens the relation -- measured, it
                             -- waits behind AccessExclusiveLock on the
                             -- partition -- so it is called only for an index
                             -- that has a predicate.
                             'is_valid', ix.indisvalid,
                             'is_unique', ix.indisunique,
                             'method', am.amname,
                             'predicate', CASE WHEN ix.indpred IS NULL THEN ''
                                               ELSE pg_get_expr(ix.indpred, ix.indrelid) END,
                             'options', COALESCE(TO_JSONB(ic.reloptions), '[]'::jsonb),
                             'has_expressions', (0 = ANY(ix.indkey)),
                             'constraint_backed', EXISTS (SELECT 1 FROM pg_constraint k
                                                           WHERE k.conindid = ix.indexrelid),
                             'columns', COALESCE((SELECT JSONB_AGG(a.attname ORDER BY k.ord)
                                           FROM unnest(ix.indkey) WITH ORDINALITY AS k(attnum, ord)
                                           JOIN pg_attribute a ON a.attrelid = pc.oid
                                                              AND a.attnum = k.attnum), '[]'::jsonb),
                             'key_column_count', ix.indnkeyatts,
                             'column_order', COALESCE((SELECT JSONB_AGG(
                                                CASE WHEN (o.opt & 1) = 1 THEN 'desc'
                                                     ELSE 'asc' END ||
                                                CASE WHEN (o.opt & 2) = 2 THEN ' nulls first'
                                                     ELSE ' nulls last' END
                                                ORDER BY o.ord)
                                               FROM unnest(ix.indoption) WITH ORDINALITY AS o(opt, ord)
                                              WHERE o.ord <= ix.indnkeyatts), '[]'::jsonb),
                             'column_opclasses', COALESCE((SELECT JSONB_AGG(
                                                    CASE WHEN oc.opcdefault THEN ''
                                                         ELSE oc.opcname END
                                                    ORDER BY c.ord)
                                                   FROM unnest(ix.indclass) WITH ORDINALITY AS c(oid, ord)
                                                   JOIN pg_opclass oc ON oc.oid = c.oid
                                                  WHERE c.ord <= ix.indnkeyatts), '[]'::jsonb)))
                      FROM pg_index ix JOIN pg_class ic ON ic.oid = ix.indexrelid
                      JOIN pg_am am ON am.oid = ic.relam
                     WHERE ix.indrelid = pc.oid), '{}'::jsonb))
                 ORDER BY pn.nspname, pc.relname)
          FROM pg_inherits pi
          JOIN pg_class pc ON pc.oid = pi.inhrelid
          JOIN pg_namespace pn ON pn.oid = pc.relnamespace
         WHERE pi.inhparent = t.oid AND t.relkind = 'p'), '[]'::jsonb),
     -- Partition-key text, e.g. "RANGE (at)". The planner needs the key COLUMN
     -- to render the CHECK constraint that turns an ATTACH from a full scan
     -- into a catalog change (measured: 98ms vs 0.9ms on 2M rows).
     'partition_key', CASE WHEN t.relkind = 'p'
                           THEN PG_GET_PARTKEYDEF(t.oid) END,
     -- A DEFAULT partition has to be scanned on every ATTACH, to prove it
     -- holds no row belonging to the new bounds. That cost belongs to the
     -- DEFAULT, not to the candidate, so no CHECK on the candidate avoids it:
     -- measured at 165ms with a 2M-row default, against 0.9ms without one.
     'default_partition', (SELECT pn.nspname || '.' || pc.relname
                             FROM pg_inherits pi
                             JOIN pg_class pc ON pc.oid = pi.inhrelid
                             JOIN pg_namespace pn ON pn.oid = pc.relnamespace
                            WHERE pi.inhparent = t.oid
                              AND PG_GET_EXPR(pc.relpartbound, pc.oid) = 'DEFAULT'),
     -- And how much it holds, because that is what the scan costs: creating a
     -- partition beside a DEFAULT reads every row of the default, under
     -- AccessExclusiveLock on it -- measured, 47 ms for 1M rows.
     'default_partition_rows', (SELECT pc.reltuples::bigint
                             FROM pg_inherits pi
                             JOIN pg_class pc ON pc.oid = pi.inhrelid
                            WHERE pi.inhparent = t.oid
                              AND PG_GET_EXPR(pc.relpartbound, pc.oid) = 'DEFAULT'),
     -- A partition left half-detached by an interrupted DETACH CONCURRENTLY.
     -- It is still in pg_inherits, still reports relispartition, and only this
     -- flag says the cluster is mid-operation and needs FINALIZE.
     'detach_pending', COALESCE((SELECT JSONB_AGG(pn.nspname || '.' || pc.relname)
                               FROM pg_inherits pi
                               JOIN pg_class pc ON pc.oid = pi.inhrelid
                               JOIN pg_namespace pn ON pn.oid = pc.relnamespace
                              WHERE pi.inhparent = t.oid
                                AND pi.inhdetachpending), '[]'::jsonb),
     -- The parent's partitioned indexes. Anything here without a match on the
     -- candidate is BUILT during ATTACH, under AccessExclusiveLock on the
     -- candidate -- which is what made the first measurement of this recipe
     -- read as though a CHECK constraint bought nothing.
     'partitioned_indexes', COALESCE((
        SELECT JSONB_OBJECT_AGG(ic.relname,
                 PG_GET_INDEXDEF(i.indexrelid))
          FROM pg_index i
          JOIN pg_class ic ON ic.oid = i.indexrelid
         WHERE i.indrelid = t.oid AND ic.relkind = 'I'), '{}'::jsonb)
   ) FROM target t),
  JSONB_BUILD_OBJECT('exists', false))
)SQL";

// Everything that is not a relation, and -- for anything droppable -- what
// depends on it.
//
// The dependants are the point. Measured (spike S18, 18.6), PostgreSQL refuses
// to drop a type, a function or a sequence that anything uses, and names the
// dependant every time:
//
//   ERROR: cannot drop type mood because other objects depend on it
//   DETAIL: column m of table uses_mood depends on type mood
//
// pg_depend answers the same question beforehand, so the planner refuses
// precisely instead of letting execution fail with a hint suggesting CASCADE.
// One query per object, $1 = kind, $2 = name, $3 = schema (ignored where the
// object is not schema-qualified).
// A text search configuration: its mapping, what the parser calls its token
// types, every dictionary a mapping could name, and what was built with it.
//
// The last is the reason this kind exists apart from alter_object. An index on
// to_tsvector('cfg', col) holds vectors computed with the mapping as it was,
// and after ALTER MAPPING it keeps them -- measured on 18.6: a row indexed
// before the change was found by neither the old spelling nor the new until
// REINDEX. PostgreSQL records the dependency (pg_depend, on the regconfig
// constant in the index expression), so the indexes can be named.
//
// relpages rather than pg_relation_size(): the size function takes a lock and
// waits behind an ALTER, as noted for the table observation.
inline constexpr const char* kTsConfigObservationSql = R"SQL(
SELECT JSONB_BUILD_OBJECT(
  'exists', true,
  'kind', 'tsconfig',
  'tokens', COALESCE((SELECT JSONB_AGG(t.alias ORDER BY t.tokid)
                        FROM ts_token_type(c.cfgparser) t), '[]'::jsonb),
  'mapping', COALESCE((
     SELECT JSONB_OBJECT_AGG(m.alias, m.dicts)
       FROM (SELECT t.alias,
                    JSONB_AGG(dn.nspname || '.' || d.dictname ORDER BY m.mapseqno) AS dicts
               FROM pg_ts_config_map m
               JOIN ts_token_type(c.cfgparser) t ON t.tokid = m.maptokentype
               JOIN pg_ts_dict d ON d.oid = m.mapdict
               JOIN pg_namespace dn ON dn.oid = d.dictnamespace
              WHERE m.mapcfg = c.oid
              GROUP BY t.alias) m), '{}'::jsonb),
  'dictionaries', COALESCE((
     SELECT JSONB_AGG(JSONB_BUILD_OBJECT(
              'schema', dn.nspname, 'name', d.dictname,
              'visible', pg_ts_dict_is_visible(d.oid)))
       FROM pg_ts_dict d JOIN pg_namespace dn ON dn.oid = d.dictnamespace), '[]'::jsonb),
  'indexes', COALESCE((
     SELECT JSONB_AGG(JSONB_BUILD_OBJECT(
              'schema', xn.nspname, 'index', x.relname,
              'table', tn.nspname || '.' || t.relname,
              'partitioned', x.relkind = 'I',
              'bytes', x.relpages::bigint * current_setting('block_size')::bigint)
            ORDER BY xn.nspname, x.relname)
       FROM (SELECT DISTINCT objid FROM pg_depend
              WHERE refclassid = 'pg_ts_config'::regclass AND refobjid = c.oid
                AND classid = 'pg_class'::regclass) dep
       JOIN pg_class x ON x.oid = dep.objid AND x.relkind IN ('i', 'I')
       JOIN pg_namespace xn ON xn.oid = x.relnamespace
       JOIN pg_index i ON i.indexrelid = x.oid
       JOIN pg_class t ON t.oid = i.indrelid
       JOIN pg_namespace tn ON tn.oid = t.relnamespace
      -- A partition's index is rebuilt with its parent's.
      WHERE NOT x.relispartition), '[]'::jsonb),
  'other_dependents', COALESCE((
     SELECT JSONB_AGG(DISTINCT PG_DESCRIBE_OBJECT(d.classid, d.objid, d.objsubid))
       FROM pg_depend d
      WHERE d.refclassid = 'pg_ts_config'::regclass AND d.refobjid = c.oid
        AND d.deptype = 'n'
        AND NOT (d.classid = 'pg_class'::regclass AND EXISTS (
              SELECT 1 FROM pg_class x WHERE x.oid = d.objid AND x.relkind IN ('i', 'I')))),
     '[]'::jsonb)
)
  FROM pg_ts_config c
  JOIN pg_namespace n ON n.oid = c.cfgnamespace
 WHERE c.cfgname = $1 AND n.nspname = $2
)SQL";

inline constexpr const char* kObjectObservationSql = R"SQL(
WITH target AS (
  SELECT CASE $1
    WHEN 'schema'    THEN (SELECT oid FROM pg_namespace WHERE nspname = $2)
    WHEN 'extension' THEN (SELECT oid FROM pg_extension WHERE extname = $2)
    WHEN 'type'      THEN (SELECT t.oid FROM pg_type t
                             JOIN pg_namespace n ON n.oid = t.typnamespace
                            WHERE t.typname = $2 AND n.nspname = $3)
    WHEN 'sequence'  THEN (SELECT c.oid FROM pg_class c
                             JOIN pg_namespace n ON n.oid = c.relnamespace
                            WHERE c.relname = $2 AND n.nspname = $3
                              AND c.relkind = 'S')
    WHEN 'function'  THEN (SELECT p.oid FROM pg_proc p
                             JOIN pg_namespace n ON n.oid = p.pronamespace
                            WHERE p.proname = $2 AND n.nspname = $3
                            ORDER BY p.oid LIMIT 1)
    END AS oid,
    CASE $1
      WHEN 'schema' THEN 'pg_namespace' WHEN 'extension' THEN 'pg_extension'
      WHEN 'type' THEN 'pg_type' WHEN 'function' THEN 'pg_proc'
      ELSE 'pg_class' END::regclass AS classid
)
SELECT COALESCE((
  SELECT JSONB_BUILD_OBJECT(
    'exists', true,
    'kind', $1,
    -- What would block a drop. pg_describe_object renders each dependant the
    -- way PostgreSQL's own error message does, so the refusal reads like the
    -- one the author would otherwise have hit.
    'depended_on_by', COALESCE((
       SELECT JSONB_AGG(DISTINCT PG_DESCRIBE_OBJECT(d.classid, d.objid, d.objsubid))
         FROM pg_depend d
        -- deptype 'n' (normal) ONLY. An 'a' (auto) dependency is dropped WITH
       -- the object rather than blocking it -- a domain's own CHECK
       -- constraints, a sequence owned by a column -- so counting those made
       -- pg_laswell refuse to drop any domain that had a constraint, which is
       -- very nearly every domain. Found by the conformance suite.
       WHERE d.refobjid = t.oid AND d.refclassid = t.classid
          AND d.deptype = 'n'
          AND NOT (d.classid = t.classid AND d.objid = t.oid)), '[]'::jsonb),
    -- Enum labels, so add_enum_value can report satisfied instead of failing
    -- on a duplicate, and so the plan can show the resulting order.
    'enum_labels', CASE WHEN $1 = 'type' THEN COALESCE((
       SELECT JSONB_AGG(e.enumlabel ORDER BY e.enumsortorder)
         FROM pg_enum e WHERE e.enumtypid = t.oid), '[]'::jsonb) END,
    'type_kind', CASE WHEN $1 = 'type' THEN
       (SELECT CASE ty.typtype WHEN 'e' THEN 'enum' WHEN 'd' THEN 'domain'
                               WHEN 'c' THEN 'composite' WHEN 'r' THEN 'range'
                               ELSE 'base' END
          FROM pg_type ty WHERE ty.oid = t.oid) END,
    'version', CASE WHEN $1 = 'extension' THEN
       (SELECT extversion FROM pg_extension WHERE oid = t.oid) END,
    'schema', CASE WHEN $1 = 'extension' THEN
       (SELECT n.nspname FROM pg_extension e
          JOIN pg_namespace n ON n.oid = e.extnamespace WHERE e.oid = t.oid) END,
    -- A function's identity is its argument types, not its name; the planner
    -- needs the full signature to emit a legal DROP.
    'signature', CASE WHEN $1 = 'function' THEN
       (SELECT p.oid::regprocedure::text FROM pg_proc p WHERE p.oid = t.oid) END,
    'returns', CASE WHEN $1 = 'function' THEN
       (SELECT PG_GET_FUNCTION_RESULT(p.oid) FROM pg_proc p WHERE p.oid = t.oid) END,
    -- A function's input arguments in order: name (NULL when unnamed), type and
    -- type category. Read by the Citus module to check a distribution argument
    -- before Citus does -- it refuses a name that does not exist or a position
    -- out of range (22023), and ACCEPTS a type that cannot be coerced to the
    -- group's, after which every call fails. IN and INOUT only: an OUT argument
    -- is not something a caller passes, and $n counts the ones it does.
    'arguments', CASE WHEN $1 = 'function' THEN COALESCE((
       SELECT JSONB_AGG(JSONB_BUILD_OBJECT(
                'name', NULLIF(a.name, ''),
                'type_oid', a.typ::bigint,
                'type', format_type(a.typ, NULL),
                'category', ty.typcategory::text) ORDER BY a.ord)
         FROM pg_proc pp,
              LATERAL unnest(pp.proargtypes::oid[]) WITH ORDINALITY AS a0(typ, ord)
              LEFT JOIN LATERAL (
                SELECT (pp.proargnames)[
                         -- proargnames spans ALL arguments when any are OUT;
                         -- proargtypes lists only the inputs. Map input
                         -- position to overall position through proargmodes.
                         CASE WHEN pp.proargmodes IS NULL THEN a0.ord::int
                         ELSE (SELECT m.pos FROM (
                                 SELECT row_number() OVER () AS pos, mode
                                   FROM unnest(pp.proargmodes) AS mode) m
                                WHERE m.mode IN ('i','b','v')
                                ORDER BY m.pos OFFSET a0.ord - 1 LIMIT 1)
                         END] AS name) nm ON true
              CROSS JOIN LATERAL (SELECT a0.typ, a0.ord, nm.name) a
              JOIN pg_type ty ON ty.oid = a.typ
        WHERE pp.oid = t.oid), '[]'::jsonb) END,
    'owner', CASE $1
       WHEN 'function' THEN (SELECT PG_GET_USERBYID(proowner) FROM pg_proc WHERE oid = t.oid)
       WHEN 'type' THEN (SELECT PG_GET_USERBYID(typowner) FROM pg_type WHERE oid = t.oid)
       WHEN 'schema' THEN (SELECT PG_GET_USERBYID(nspowner) FROM pg_namespace WHERE oid = t.oid)
       END,
    -- For a schema: what is still inside it. Dropping a non-empty schema is
    -- refused without CASCADE, and CASCADE here is the widest blast radius in
    -- the whole tool.
    'contains', CASE WHEN $1 = 'schema' THEN COALESCE((
       SELECT JSONB_AGG(c.relname ORDER BY c.relname)
         FROM pg_class c WHERE c.relnamespace = t.oid
          AND c.relkind IN ('r','p','v','m','S','f')), '[]'::jsonb) END)
  FROM target t WHERE t.oid IS NOT NULL),
  JSONB_BUILD_OBJECT('exists', false, 'kind', $1))
)SQL";

// Extensions that could be installed, with their versions -- so create_extension
// can refuse a name the server cannot satisfy rather than emitting a statement
// that fails, and can say which version it would get.
inline constexpr const char* kAvailableExtensionSql = R"SQL(
SELECT JSONB_BUILD_OBJECT(
  'available', EXISTS (SELECT 1 FROM pg_available_extensions WHERE name = $1),
  'default_version', (SELECT default_version FROM pg_available_extensions
                       WHERE name = $1))
)SQL";

// Server-wide readings: the connection budget (spike S12) and how busy the
// server is right now. The application's OWN pool limit is the ceiling that
// actually matters and is invisible from here, so it is configuration; what
// this reports is the server's, plus enough to say so honestly.
inline const char* kServerObservationSql = R"SQL(
SELECT JSONB_BUILD_OBJECT(
  'max_connections', current_setting('max_connections')::int,
  'reserved_connections',
      current_setting('superuser_reserved_connections')::int
      + COALESCE(NULLIF(current_setting('reserved_connections', true), '')::int, 0),
  'current_backends', (SELECT COUNT(*) FROM pg_stat_activity),
  'active_backends', (SELECT COUNT(*) FROM pg_stat_activity WHERE state = 'active'),
  'ungranted_locks', (SELECT COUNT(*) FROM pg_locks WHERE NOT granted),
  'oldest_xact_age_s', (SELECT ROUND(EXTRACT(EPOCH FROM now() - MIN(xact_start))::numeric, 1)
                          FROM pg_stat_activity
                         WHERE xact_start IS NOT NULL AND pid <> pg_backend_pid()),
  -- Parallel worker capacity, which runs out long before connections do.
  --
  -- Measured on a stock 18.6: max_parallel_workers is 8 and
  -- max_parallel_maintenance_workers is 2. Thirty-two concurrent migrations
  -- each wanting a concurrent index build share those eight slots, and past
  -- them a build does not queue -- it silently falls back to single-threaded,
  -- and every duration the plan estimated is wrong with nothing reporting it.
  --
  -- 'parallel_workers_active' is the only live reading here; the rest are
  -- settings. There is NO cpu count available in SQL at all: the only
  -- cpu-named settings are planner cost constants, which is why host vCPUs is
  -- configuration in this tool exactly as it is in pg_licht.
  'max_worker_processes', CURRENT_SETTING('max_worker_processes')::int,
  'max_parallel_workers', CURRENT_SETTING('max_parallel_workers')::int,
  'max_parallel_maintenance_workers',
      CURRENT_SETTING('max_parallel_maintenance_workers')::int,
  'parallel_workers_active', (SELECT COUNT(*) FROM pg_stat_activity
                               WHERE backend_type = 'parallel worker'),
  -- pg_settings.setting, not current_setting(): the latter returns "256MB"
  -- with units and does not cast to a number.
  'maintenance_work_mem_kb', (SELECT setting::bigint FROM pg_settings
                               WHERE name = 'maintenance_work_mem'),
  -- In bytes, whatever unit it was set in. The one memory figure every server
  -- is tuned by, and the basis of the limit an index build's memory is raised
  -- to when no ceiling is configured (planner_base.h).
  'shared_buffers_bytes', pg_size_bytes(current_setting('shared_buffers')),
  'is_in_recovery', pg_is_in_recovery(),
  'now', now()
)
)SQL";

// The size of a table some of whose leaves have no statistics: each such leaf
// measured, each other leaf at its relpages, summed. A plain table is its own
// one leaf.
//
// pg_relation_size and not pg_table_size: the heap alone is what relpages
// counts, so the figure is the one size_estimate will give once the leaf has
// been analysed, and a plan made before autovacuum reaches a freshly loaded
// table states the size a plan made after it does. It opens the relation with
// AccessShareLock all the same -- which is why only a leaf with no statistics
// is measured, and why the caller bounds the wait.
inline const char* kUnanalysedSizeSql = R"SQL(
SELECT COALESCE(SUM(CASE WHEN st.seen IS NULL THEN pg_relation_size(leaf.oid)
                         ELSE leaf.relpages::bigint * 8192 END), 0)::bigint,
       COUNT(*) FILTER (WHERE st.seen IS NULL)
  FROM pg_class c
  JOIN pg_namespace n ON n.oid = c.relnamespace
 CROSS JOIN LATERAL (SELECT c.oid, c.relpages
                      WHERE c.relkind IN ('r', 'm')
                     UNION ALL
                     SELECT lc.oid, lc.relpages
                       FROM pg_partition_tree(c.oid) lt
                       JOIN pg_class lc ON lc.oid = lt.relid
                      WHERE c.relkind = 'p' AND lt.isleaf
                        AND lc.relkind = 'r') leaf
  LEFT JOIN LATERAL (SELECT GREATEST(s.last_vacuum, s.last_autovacuum,
                                     s.last_analyze, s.last_autoanalyze) AS seen
                       FROM pg_stat_all_tables s
                      WHERE s.relid = leaf.oid) st ON true
 WHERE n.nspname = $1 AND c.relname = $2
)SQL";

inline std::string strip_trailing_semicolon(const std::string& s) {
  auto end = s.find_last_not_of(" \n\t\r");
  if (end == std::string::npos) return {};
  if (s[end] == ';') {
    end = s.find_last_not_of(" \n\t\r", end == 0 ? 0 : end - 1);
    if (end == std::string::npos) return {};
  }
  return s.substr(0, end + 1);
}

}  // namespace detail

// How stale an estimate may be before it is worth paying AccessShareLock for a
// measured size. One hour, and only when the estimate is near a decision
// threshold -- see escalate_size below.
inline constexpr int kEstimateStalenessSeconds = 3600;

// Observation must never queue behind the very lock it is trying to report.
//
// pg_get_indexdef() opens the index relation and so takes AccessShareLock:
// measured 2026-09-05 on 18.6, it blocks outright behind an AccessExclusiveLock,
// while plain pg_class/pg_index/pg_attribute column reads and format_type() do
// not. Without a bound, observing a table mid-ALTER would hang for the length
// of the ALTER -- the planner's own measurement blocking on the thing it is
// planning around, which is the exact hazard documented for pg_table_size().
inline constexpr int kObservationLockTimeoutMs = 2000;
// How long a rehearsal waits for an exclusive lock after it holds the weaker
// one: what one attempt of the job waits (executor.h, kExclusiveTryMs).
inline constexpr int kRehearsalExclusiveTryMs = 200;

// SQLSTATE 55P03, lock_not_available. Matched by code because libpqxx declares
// no exception class for it -- the same rule the rest of this codebase follows:
// type where libpqxx has a class, SQLSTATE where it does not.
inline bool is_lock_not_available(const pqxx::sql_error& e) {
  return std::string(e.sqlstate()) == "55P03";
}

// Vendor module observation queries, at namespace scope so the class below can
// name them. Empty when no module is enabled.
#include "modules/enabled_observer_headers.h"

class Catalog {
 public:
  explicit Catalog(const ConnConfig& cfg, ConnectionCache* cache = nullptr)
      : cfg_(cfg), cache_(cache) {}

  // Gathers everything the planner needs for the tables a spec names.
  // Observes non-relation objects. `keys` are "kind:schema.name" or
  // "kind:name" for the unqualified ones (schema, extension).
  void observe_objects(pqxx::work& txn, Observations& obs,
                       const std::vector<std::string>& keys) {
    for (const auto& key : keys) {
      if (obs.objects.contains(key)) continue;
      const auto colon = key.find(':');
      if (colon == std::string::npos) continue;
      const auto kind = key.substr(0, colon);
      auto rest = key.substr(colon + 1);
      std::string schema, name;
      const auto dot = rest.find('.');
      if (dot == std::string::npos) {
        name = rest;
      } else {
        schema = rest.substr(0, dot);
        name = rest.substr(dot + 1);
      }
      if (kind == "tsconfig") {
        const auto c = txn.exec(detail::kTsConfigObservationSql, pqxx::params{name, schema});
        if (!c.empty() && !c[0][0].is_null()) {
          obs.objects[key] = json::parse(c[0][0].as<std::string>());
        }
        continue;
      }
      const auto r = txn.exec(detail::kObjectObservationSql,
                               pqxx::params{kind, name, schema});
      if (!r.empty() && !r[0][0].is_null()) {
        obs.objects[key] = json::parse(r[0][0].as<std::string>());
      }
      if (kind == "extension") {
        const auto a = txn.exec(detail::kAvailableExtensionSql,
                                 pqxx::params{name});
        if (!a.empty() && !a[0][0].is_null()) {
          const auto avail = json::parse(a[0][0].as<std::string>());
          obs.objects[key]["available"] = avail.value("available", false);
          obs.objects[key]["default_version"] = avail.value("default_version", json());
        }
      }
    }
  }

  // Vendor extension readings. Each enabled module contributes a block here,
  // and each one is gated on its extension actually being installed -- so the
  // key is ABSENT when the extension is not there, never an empty object.
  //
  // A planner that cannot tell "not installed" from "installed and reporting
  // nothing" refuses the wrong things in both directions, which is why this
  // costs a probe query per module rather than a COALESCE.
  //
  // absent_sql is what a module reads where its extension is NOT installed, or
  // nullptr for nothing (the key then stays absent). It exists because an
  // extension can be loaded on a server without being installed in the
  // database at hand: pg_cron lives in ONE database per cluster, and in every
  // other database the module still has to say which one that is -- and its
  // observation query cannot be used there, because a statement naming
  // cron.job does not even parse where the cron schema does not exist. A NULL
  // result leaves the key absent, as for an extension the server lacks.
  //
  // reads_applied_steps asks for one more reading: the module's OWN steps that
  // this database's ledger records as applied, newest first, under
  // "applied_steps" in its slot. It is how a module can tell an object it
  // created from the same object edited by hand since -- pg_cron's jobs live
  // in a table anyone with the role can change, and nothing else records what
  // a specification declared. Bounded (kAppliedStepsLimit), read only when the
  // ledger exists and this role may read it, and only for a module whose
  // reading is present, so a database without a ledger plans as before.
  static constexpr int kAppliedStepsLimit = 500;
  void observe_applied_steps(pqxx::work& txn, json& slot, const std::string& module) {
    // Looked up through the catalogs and tested by OID, because every
    // name-based form RAISES for a role without USAGE on the schema rather
    // than answering no. Measured on 18.6, as such a role: to_regclass(
    // 'laswell.job') and has_table_privilege('laswell.job', ...) both fail
    // "permission denied for schema laswell". This runs on every plan a
    // pg_cron server sees, so that role's every plan failed until it read
    // pg_class instead. No row means no ledger; false means not readable.
    const auto readable = txn.exec(
        "SELECT COALESCE((SELECT has_schema_privilege(n.oid, 'USAGE')"
        "                    AND has_table_privilege(c.oid, 'SELECT')"
        "                   FROM pg_class c"
        "                   JOIN pg_namespace n ON n.oid = c.relnamespace"
        "                  WHERE n.nspname = 'laswell' AND c.relname = 'job'), false)");
    if (readable.empty() || !readable[0][0].as<bool>()) return;
    const auto r = txn.exec(
        "SELECT COALESCE(JSONB_AGG(s.step ORDER BY s.finished_at DESC, s.n DESC), "
        "'[]'::jsonb) FROM ("
        "  SELECT st AS step, j.finished_at, e.n"
        "    FROM laswell.job j"
        "   CROSS JOIN LATERAL JSONB_ARRAY_ELEMENTS(j.plan->'steps')"
        "         WITH ORDINALITY AS e(st, n)"
        "   WHERE j.state = 'succeeded' AND starts_with(st->>'kind', $1)"
        "   ORDER BY j.finished_at DESC, e.n DESC LIMIT $2) s",
        pqxx::params{module + "_", kAppliedStepsLimit});
    if (!r.empty() && !r[0][0].is_null()) {
      slot["applied_steps"] = json::parse(r[0][0].as<std::string>());
    }
  }

  void observe_extensions(pqxx::work& txn, Observations& obs) {
#define PGLASWELL_OBSERVE(module_name, present_sql, observation_sql, absent_sql, \
                          reads_applied_steps)                                 \
    do {                                                                      \
      /* In a savepoint: a module's reading is one statement over a vendor's   \
         catalogs and functions, and one that raises -- a role without USAGE   \
         on a schema, a chunk dropped as it was read, an older release of the  \
         extension -- used to fail the whole observation, and with it every    \
         plan on that server, with the vendor's raw error. It now fails that   \
         module's reading alone, and the planner says which and why. */        \
      txn.exec("SAVEPOINT laswell_module_reading");                           \
      try {                                                                   \
        const auto probe = txn.exec(present_sql);                             \
        const bool present = !probe.empty() && probe[0][0].as<bool>();        \
        const char* const sql = present ? (observation_sql) : (absent_sql);   \
        if (sql != nullptr) {                                                 \
          const auto r = txn.exec(sql);                                       \
          if (!r.empty() && !r[0][0].is_null()) {                             \
            obs.extensions[module_name] = json::parse(r[0][0].as<std::string>()); \
            if (reads_applied_steps) {                                        \
              observe_applied_steps(txn, obs.extensions[module_name], module_name); \
            }                                                                 \
          }                                                                   \
        }                                                                     \
        txn.exec("RELEASE SAVEPOINT laswell_module_reading");                 \
      } catch (const pqxx::sql_error& e) {                                    \
        txn.exec("ROLLBACK TO SAVEPOINT laswell_module_reading");             \
        obs.extensions.erase(module_name);                                    \
        obs.extension_errors[module_name] =                                   \
            std::string(e.sqlstate()) + ": " + server_message(e.what());      \
      }                                                                       \
    } while (false);
#include "modules/enabled_observers.h"
#undef PGLASWELL_OBSERVE
    (void)txn; (void)obs;
  }

  Observations observe(const std::vector<std::string>& schemas,
                       const std::vector<std::string>& tables,
                       const std::vector<std::string>& object_keys = {}) {
    if (schemas.size() != tables.size()) {
      throw std::runtime_error("observe: schema/table lists differ in length");
    }
    ReadSession s(cfg_, std::nullopt, cache_, kObservationLockTimeoutMs);
    Observations obs;
    obs.server_version = s.server_version();

    const auto server = s.txn().exec(detail::kServerObservationSql);
    if (!server.empty() && !server[0][0].is_null()) {
      obs.server = json::parse(server[0][0].as<std::string>());
    }
    obs.gathered_at = obs.server.value("now", json());
    observe_objects(s.txn(), obs, object_keys);
    observe_extensions(s.txn(), obs);

    for (std::size_t i = 0; i < schemas.size(); ++i) {
      const auto qualified = schemas[i] + "." + tables[i];
      if (obs.tables.contains(qualified)) continue;
      try {
        const auto r = s.txn().exec(detail::kTableObservationSql,
                                 pqxx::params{schemas[i], tables[i]});
        if (!r.empty() && !r[0][0].is_null()) {
          obs.tables[qualified] = json::parse(r[0][0].as<std::string>());
          // Inside the try: a leaf under a strong lock makes this table's
          // reading blocked, as an index under one does.
          measure_unanalysed(s.txn(), obs.tables[qualified], schemas[i], tables[i]);
        }
      } catch (const pqxx::sql_error& e) {
        if (!is_lock_not_available(e)) throw;
        // Something holds a strong lock on this table right now. That is not a
        // failure to report -- it is the single most important thing to report,
        // because planning a migration against a table already under
        // AccessExclusiveLock is exactly what must not happen.
        obs.tables[qualified] = json{
            {"exists", true},
            {"observation_blocked", true},
            {"blocked_reason",
             "could not read " + qualified + " within " +
                 std::to_string(kObservationLockTimeoutMs) +
                 "ms: something holds a lock that conflicts with AccessShareLock "
                 "(an ALTER TABLE, a plain CREATE INDEX, a VACUUM FULL, " +
                 // REPACK is PostgreSQL 19's; a server below it has none to name.
                 (obs.server_version >= 190000 ? "a REPACK, " : "") +
                 "or a LOCK TABLE). Use pg_licht currentLocks to see what, and "
                 "plan again once it has finished."}};
        // The transaction is aborted after a failed statement, so a fresh one
        // is needed for whatever tables remain.
        s.txn().abort();
        s.renew();
      }
    }
    return obs;
  }

  // The same reading, taken through a transaction the CALLER holds -- so it sees
  // that transaction's uncommitted DDL. A chained rehearsal plans each
  // specification against the schema the ones before it produced, and a reading
  // on any other connection would see the database as it was before the
  // rehearsal began, which is the limitation the rehearsal exists to remove.
  //
  // No lock-wait recovery, unlike observe(): renewing the transaction would
  // throw away every earlier specification's work. A lock conflict here fails
  // the rehearsal, and it runs against a restored copy, where there is nothing
  // else to conflict with.
  Observations observe_in(pqxx::work& txn, int server_version,
                          const std::vector<std::string>& schemas,
                          const std::vector<std::string>& tables,
                          const std::vector<std::string>& object_keys = {}) {
    if (schemas.size() != tables.size()) {
      throw std::runtime_error("observe_in: schema/table lists differ in length");
    }
    Observations obs;
    obs.server_version = server_version;
    const auto server = txn.exec(detail::kServerObservationSql);
    if (!server.empty() && !server[0][0].is_null()) {
      obs.server = json::parse(server[0][0].as<std::string>());
    }
    obs.gathered_at = obs.server.value("now", json());
    observe_objects(txn, obs, object_keys);
    observe_extensions(txn, obs);
    for (std::size_t i = 0; i < schemas.size(); ++i) {
      const auto qualified = schemas[i] + "." + tables[i];
      if (obs.tables.contains(qualified)) continue;
      const auto r = txn.exec(detail::kTableObservationSql,
                               pqxx::params{schemas[i], tables[i]});
      if (!r.empty() && !r[0][0].is_null()) {
        obs.tables[qualified] = json::parse(r[0][0].as<std::string>());
        measure_unanalysed(txn, obs.tables[qualified], schemas[i], tables[i]);
      }
    }
    return obs;
  }

  // Proves a whole plan actually works, in a transaction that never commits.
  //
  // This is the property the project was conceived around: almost all
  // PostgreSQL DDL is transactional, so the earlier steps of a plan can be
  // APPLIED, the later steps checked against the schema they produce, and the
  // whole thing rolled back. Statement-by-statement checking cannot do this --
  // a backfill referencing a column that step 0 adds does not parse until step
  // 0 has run, and that is the ordinary case, not an edge one.
  //
  // Three honest costs, all bounded and all reported:
  //
  //  - It takes the real locks. An ALTER TABLE here takes AccessExclusiveLock,
  //    briefly, and rolls it back. lock_timeout bounds the attempt so a dry run
  //    can never queue behind anything, and it is the same lock the migration
  //    would take anyway -- but it IS a side effect of planning, so it is
  //    opt-outable and the result says whether it ran.
  //  - CREATE INDEX CONCURRENTLY cannot run inside a transaction block, so it
  //    is skipped and reported as unverified rather than silently passed.
  //  - The backfill is EXPLAINed, never executed. ANALYZE is never used.
  // COPY ... FROM STDIN, from a step's detail. Shared by the dry run and, in
  // spirit, by executor.h::run_copy -- pqxx::stream_to is libpqxx's own way to
  // send COPY data, and it builds the statement itself, which is why the
  // planner emits exactly the form it produces.
  // ONE implementation, called by the dry run here and by executor.h::run_copy.
  // There were two, differing in ways that were nobody's intent: one quoted
  // column names by concatenating a quote character, the other did the same a
  // few lines later, and the cell loop was written out twice. A COPY payload
  // is the one place where "what ran" is not entirely in the SQL, so the two
  // halves of the project that send one had better send it identically.
  //
  // `written` is a reference rather than a return value because the caller
  // needs the count even when this throws: a failed COPY records how many rows
  // had been handed to the stream before the server refused one.
  static void stream_copy(WriteSession& session, const json& detail,
                          long long& written) {
    stream_copy(session.txn(), detail, written);
  }
  static void stream_copy(pqxx::work& txn, const json& detail, long long& written) {
    std::vector<std::string> columns;
    for (const auto& c : detail.value("copy_columns", json::array())) {
      columns.push_back(pglaswell::detail::quote_identifier(c.get<std::string>()));
    }
    // copy_relation, not qualified: stream_to splices the path straight into
    // the COPY statement, so it has to be the quoted form.
    auto stream = pqxx::stream_to::raw_table(
        txn,
        detail.value("copy_relation", detail.value("qualified", "")),
        pglaswell::detail::join(columns, ", "));
    for (const auto& row : detail.value("copy_rows", json::array())) {
      // Each cell as its own optional<string>: a JSON null becomes a real SQL
      // NULL rather than the four characters "null", which is the difference
      // between an absent value and a literal that happens to spell one.
      // Numbers and booleans go as their canonical text, which is what COPY's
      // text format expects and what the column's own type then parses.
      std::vector<std::optional<std::string>> cells;
      cells.reserve(row.size());
      for (const auto& cell : row) {
        if (cell.is_null()) cells.emplace_back(std::nullopt);
        else if (cell.is_string()) cells.emplace_back(cell.get<std::string>());
        else if (cell.is_boolean()) cells.emplace_back(cell.get<bool>() ? "true" : "false");
        else cells.emplace_back(cell.dump());
      }
      stream.write_row(cells);
      ++written;
    }
    stream.complete();
  }

  // What failed, as three separate facts rather than one sentence.
  //
  // It used to be a single string, and the deployment binary printed none of it
  // -- so a spec that PostgreSQL rejected reported only "the plan failed when
  // applied to a rolled-back transaction" and invited a defect report, while
  // the server had said exactly what was wrong. The server's answer is the
  // whole value of this check; throwing it away left the check saying only
  // that it had run.
  struct Problem {
    int step = -1;
    std::string sqlstate;   // "0A000". Empty when the failure carried none.
    std::string message;    // the server's own words, without ERROR: or newline
    std::string statement;  // the statement that produced it
  };

  struct DryRun {
    bool ran = false;
    // Why a step could only be checked WEAKLY, when that is the case. Empty
    // when every step was either fully checked or not reached.
    std::string weak_verification;
    std::vector<Problem> problems;
    std::vector<int> unverified_steps;  // could not be included, or not reached
    std::string skipped_reason;
    int timed_out_at = -1;
    // The step at which an exclusive lock was not available within the short
    // wait a rehearsal allows itself; -1 when every lock was had.
    int lock_unavailable_at = -1;
    bool depends_on_skipped = false;
    // The step that failed after one was skipped, with its statement and the
    // server's answer, and the steps of this plan that had been skipped by
    // then. Known where the gap is found, and thrown away there until now:
    // "incomplete" was all a reader got, with no way to tell which step or
    // why short of planning the specification again by hand.
    Problem gap;
    std::vector<int> skipped_steps;
    // Steps that were not run and whose definition was accepted on an empty
    // copy of their table. Still unverified: the build itself was not tried.
    std::vector<int> definition_checked;
  };

  // pqxx hands back the server's line verbatim -- "ERROR:  extension ...\n".
  // The prefix and the newline are presentation, and this is a field, so they
  // are stripped here rather than by every reader.
  static std::string server_message(const std::string& raw) {
    std::string m = raw;
    const std::string prefix = "ERROR:";
    if (m.rfind(prefix, 0) == 0) m.erase(0, prefix.size());
    while (!m.empty() && (m.back() == '\n' || m.back() == '\r' || m.back() == ' ')) {
      m.pop_back();
    }
    std::size_t i = 0;
    while (i < m.size() && (m[i] == ' ' || m[i] == '\t')) ++i;
    return m.substr(i);
  }

  // `copy_payloads` is parallel to `steps`: a null entry for an ordinary step,
  // and for a copy_rows step the {copy_columns, copy_rows, qualified} detail its
  // rows travel in. COPY is the one statement whose work is not entirely in its
  // SQL, so a dry run that only had the statement could not check it at all --
  // and skipping it would leave the column count, the types and every
  // constraint on the table unverified, which is most of what a COPY can get
  // wrong. Streamed for real here, inside the transaction that is rolled back.
  // ONE statement, checked inside an open transaction. Throws the pqxx::sql_error
  // PostgreSQL raised when it fails; returns true when the check was only WEAK.
  //
  // DDL is executed for real -- the caller rolls it back -- because that is the
  // one check that proves a later step can see what an earlier one made. A
  // query is PLANNED, never executed: EXPLAIN (GENERIC_PLAN) on PG16+, which
  // plans $1/$2 without binding values, and PREPARE as the fallback.
  //
  // GENERIC_PLAN is unavailable on a Citus table at any server version, and it
  // fails in more than one way -- "EXPLAIN GENERIC_PLAN is currently not
  // supported for Citus tables" (XX000), "could not create distributed plan"
  // (0A000), and for an explicitly cast parameter "no value found for parameter
  // 1" (42704). Matching those strings was the first attempt and was brittle by
  // construction: the third was found only when a new kind emitted a cast. So
  // GENERIC_PLAN's failure is never itself reported. PREPARE decides: if it
  // fails, ITS error is the real one; if it succeeds, the statement is well
  // formed and plannable and the only thing lost is the stronger check.
  //
  // That loss is reported, not hidden. Measured on Citus 13: PREPARE accepts a
  // multi-shard SELECT ... FOR UPDATE that EXECUTE then refuses, because Citus
  // plans at execution time. An earlier version called such a step verified --
  // a false success, which is worse than a false failure because the dry run
  // exists to be believed.
  //
  // The SAVEPOINT is required rather than tidy: a failed statement aborts the
  // transaction, and without one the fallback would fail with 25P02.
  //
  // `execute` overrides the classification for a step whose statements CHANGE
  // THE SCHEMA through a SELECT -- Citus's create_distributed_table and
  // create_reference_table are function calls. Classified by their first word
  // they were planned and never run, so no dry run ever distributed anything,
  // and a later specification colocating with the table was refused for
  // colocating with something "not distributed". The planner marks such a step
  // (detail rehearse_by = "execution"); this does not guess from function names.
  static bool verify_statement(pqxx::work& txn, const std::string& stmt,
                               int server_version, bool execute = false) {
    const auto head = stmt.substr(0, stmt.find_first_of(" \n"));
    const bool is_query =
        !execute &&
        (stmt.rfind("WITH", 0) == 0 || head == "UPDATE" || head == "INSERT" ||
         head == "SELECT" || head == "DELETE" || head == "MERGE");
    if (!is_query) {
      txn.exec(stmt);  // real DDL; the caller rolls it back
      return false;
    }
    if (server_version >= 160000) {
      txn.exec("SAVEPOINT laswell_generic_plan");
      try {
        txn.exec("EXPLAIN (GENERIC_PLAN, FORMAT JSON) " + stmt);
        txn.exec("RELEASE SAVEPOINT laswell_generic_plan");
        return false;
      } catch (const pqxx::sql_error&) {
        txn.exec("ROLLBACK TO SAVEPOINT laswell_generic_plan");
        txn.exec("RELEASE SAVEPOINT laswell_generic_plan");
      }
    }
    txn.exec("PREPARE laswell_dry AS " + stmt);
    txn.exec("DEALLOCATE laswell_dry");
    return true;
  }

  // The definition of a statement the rehearsal will not run, tried on an empty
  // temporary copy of its table, inside a savepoint that takes the copy away
  // again. Returns the server's refusal of the DEFINITION, if any. `checked` is
  // false when the copy could not be made at all -- the role lacks TEMP on the
  // database, the table is locked, or it is not there because an earlier step
  // was itself left out -- which is nothing found, and nothing verified.
  //
  // LIKE with INCLUDING GENERATED, so an index on a generated column has its
  // column; nothing else of the table matters to an index definition, and
  // nothing else is copied.
  static std::optional<Problem> check_on_empty_copies(pqxx::work& txn, const json& checks,
                                                      bool& checked) {
    checked = false;
    const auto back = [&txn] {
      txn.exec("ROLLBACK TO SAVEPOINT laswell_empty_copy");
      txn.exec("RELEASE SAVEPOINT laswell_empty_copy");
    };
    for (const auto& c : checks) {
      const auto of = c.value("of", "");
      const auto stmt = detail::strip_trailing_semicolon(c.value("sql", ""));
      if (of.empty() || stmt.empty()) continue;
      txn.exec("SAVEPOINT laswell_empty_copy");
      try {
        txn.exec("CREATE TEMP TABLE laswell_shape (LIKE " + of +
                 " INCLUDING GENERATED) ON COMMIT DROP");
      } catch (const pqxx::sql_error&) {
        back();
        checked = false;
        return std::nullopt;
      }
      try {
        txn.exec(stmt);
      } catch (const pqxx::sql_error& e) {
        const Problem p{-1, std::string(e.sqlstate()), server_message(e.what()),
                        stmt + "   -- on an empty copy of " + of};
        back();
        return p;
      }
      back();
      checked = true;
    }
    return std::nullopt;
  }

  // How a rehearsal of one plan's steps ended. Rollback is the CALLER's choice:
  // a single-plan dry run discards everything; a chained rehearsal discards only
  // the failing specification, back to its savepoint, and keeps going.
  enum class Rehearsal { kOk, kFailed, kTimedOut, kGap };

  // Every step of one plan, in order, inside `txn`. Records what happened in
  // `out`; never rolls back.
  //
  // `skipped_any` is the caller's so it can outlive one plan. Once a step has
  // been skipped -- a CREATE INDEX CONCURRENTLY cannot run in a transaction --
  // anything after it may depend on what that step would have made, so a
  // failure after a skip is a gap the REHEARSAL created, not a defect, and is
  // reported as unverified rather than as a problem.
  static Rehearsal rehearse_steps(
      pqxx::work& txn,
      const std::vector<std::pair<int, std::vector<std::string>>>& steps,
      const std::vector<bool>& txn_forbidden, int server_version,
      const std::vector<json>& copy_payloads, DryRun& out, bool& skipped_any,
      const std::vector<bool>& execute = {}, const std::vector<json>& on_copy = {},
      const std::vector<bool>& untimed = {}) {
    // A step skipped with NOTHING checked: a later definition may then be
    // refused for want of what that step would have made -- a column added by
    // a statement left out -- which is a gap and not a defect. An index build
    // whose definition passed leaves no such doubt for the next build.
    bool skipped_unchecked = skipped_any;
    const auto note_unverified = [&out](int ordinal) {
      if (std::find(out.unverified_steps.begin(), out.unverified_steps.end(),
                    ordinal) == out.unverified_steps.end()) {
        out.unverified_steps.push_back(ordinal);
      }
    };
    for (std::size_t i = 0; i < steps.size(); ++i) {
      if (txn_forbidden[i]) {
        note_unverified(steps[i].first);
        out.skipped_steps.push_back(steps[i].first);
        bool checked = false;
        if (i < on_copy.size() && on_copy[i].is_array() && !on_copy[i].empty()) {
          const auto problem = check_on_empty_copies(txn, on_copy[i], checked);
          if (problem && !skipped_unchecked) {
            out.problems.push_back(Problem{steps[i].first, problem->sqlstate, problem->message,
                                          problem->statement});
            return Rehearsal::kFailed;
          }
          if (problem) checked = false;
        }
        if (checked) out.definition_checked.push_back(steps[i].first);
        else skipped_unchecked = true;
        skipped_any = true;
        continue;
      }
      if (i < copy_payloads.size() && copy_payloads[i].is_object()) {
        try {
          long long sent = 0;
          stream_copy(txn, copy_payloads[i], sent);
        } catch (const pqxx::sql_error& e) {
          out.problems.push_back(Problem{steps[i].first, std::string(e.sqlstate()),
                                        server_message(e.what()),
                                        "COPY into " +
                                            copy_payloads[i].value("qualified", "?")});
          return Rehearsal::kFailed;
        }
        continue;
      }
      // A step that takes the weaker lock first asks for the exclusive one
      // with a short timeout, as the job does (executor.h): the application
      // queues behind that request, and a planning call may not make it wait
      // for seconds. Put back after the step.
      bool short_wait = false;
      const auto& statements = steps[i].second;
      // A step that is run for its rows (tools.h, rehearsal_inputs): the one
      // statement of an unpaced insert, update, delete or merge, in a chain.
      // Its length is its table's, as in the job, so the rehearsal's statement
      // timeout does not apply to it -- and is put back for the step after.
      const bool lift_timeout = i < untimed.size() && untimed[i];
      std::string timeout_before;
      if (lift_timeout) {
        timeout_before =
            txn.exec("SELECT current_setting('statement_timeout')")[0][0].as<std::string>();
        txn.exec("SET LOCAL statement_timeout = 0");
      }
      for (std::size_t q = 0; q < statements.size(); ++q) {
        const auto& raw = statements[q];
        const auto stmt = detail::strip_trailing_semicolon(raw);
        if (stmt.empty()) continue;
        try {
          const bool run_it = i < execute.size() && execute[i];
          if (verify_statement(txn, stmt, server_version, run_it)) {
            note_unverified(steps[i].first);
            if (out.weak_verification.empty()) {
              out.weak_verification =
                  "a statement was checked by PREPARE rather than by EXPLAIN "
                  "(GENERIC_PLAN), which this server does not support for these "
                  "tables -- Citus among them. PREPARE catches a malformed "
                  "statement and not one the extension will refuse to route, "
                  "because Citus plans at execution time. Those steps are listed "
                  "as unverified rather than claimed as checked.";
            }
          }
          if (!short_wait && stmt.rfind("LOCK TABLE ", 0) == 0 &&
              stmt.find("SHARE UPDATE EXCLUSIVE") != std::string::npos) {
            // After the LAST of the weaker locks, where a step takes several.
            const bool more_locks = q + 1 < statements.size() &&
                                    statements[q + 1].rfind("LOCK TABLE ", 0) == 0;
            if (!more_locks) {
              txn.exec("SET LOCAL lock_timeout = " + std::to_string(kRehearsalExclusiveTryMs));
              short_wait = true;
            }
          }
        } catch (const pqxx::sql_error& e) {
          // The exclusive lock did not come in the short wait: something else
          // holds the table. Not a defect in the plan -- the job tries again
          // and again for it -- so everything from here on is unverified.
          if (short_wait && is_lock_not_available(e)) {
            out.lock_unavailable_at = steps[i].first;
            for (std::size_t k = i; k < steps.size(); ++k) {
              note_unverified(steps[k].first);
            }
            return Rehearsal::kTimedOut;
          }
          // A statement timeout is not a defect in the plan: the step does real
          // work that a rehearsal declines to finish. Everything from here on
          // is unverified, and saying so beats reporting a problem that is not.
          if (std::string(e.sqlstate()) == "57014") {
            out.timed_out_at = steps[i].first;
            for (std::size_t k = i; k < steps.size(); ++k) {
              note_unverified(steps[k].first);
            }
            return Rehearsal::kTimedOut;
          }
          if (skipped_any) {
            note_unverified(steps[i].first);
            out.depends_on_skipped = true;
            out.gap = Problem{steps[i].first, std::string(e.sqlstate()),
                              server_message(e.what()), stmt};
            return Rehearsal::kGap;
          }
          out.problems.push_back(Problem{steps[i].first, std::string(e.sqlstate()),
                                        server_message(e.what()), stmt});
          return Rehearsal::kFailed;
        } catch (const pqxx::broken_connection& e) {
          // libpqxx raises broken_connection for ANY server error in SQLSTATE
          // class 08, whether or not this connection is broken. Measured:
          // citus_add_node on a host that does not resolve fails with a class-08
          // error about the NODE -- "connection to the remote node ... failed"
          // -- on a connection that is perfectly healthy, and the dry run
          // escaped as a tool error instead of reporting the problem it had
          // found. It carries no SQLSTATE, so the class is all that can be said.
          if (!txn.conn().is_open()) throw;
          out.problems.push_back(Problem{steps[i].first, "08000",
                                        server_message(e.what()), stmt});
          return Rehearsal::kFailed;
        }
      }
      if (short_wait) {
        txn.exec("SET LOCAL lock_timeout = " + std::to_string(kObservationLockTimeoutMs));
      }
      if (lift_timeout) {
        txn.exec("SELECT set_config('statement_timeout', $1, true)",
                 pqxx::params{timeout_before});
      }
    }
    return Rehearsal::kOk;
  }

  // A dry run must never queue, and must never hold its locks for the length of
  // a scan: a planning call that blocks the application is worse than one that
  // declines to check.
  ConnConfig rehearsal_config() const {
    ConnConfig probe = cfg_;
    probe.executor.lock_timeout_ms = kObservationLockTimeoutMs;
    probe.statement_timeout_ms = cfg_.executor.dry_run_statement_timeout_ms;
    return probe;
  }

  // Proves ONE plan works, in a transaction that never commits.
  DryRun dry_run(const std::vector<std::pair<int, std::vector<std::string>>>& steps,
                 const std::vector<bool>& txn_forbidden, int server_version,
                 const std::vector<json>& copy_payloads = {},
                 const std::vector<bool>& execute = {},
                 const std::vector<json>& on_copy = {}) {
    DryRun out;
    WriteSession session(rehearsal_config());
    try {
      session.begin("pg_laswell/dry-run (rolled back)");
    } catch (const std::exception& e) {
      out.skipped_reason = std::string("could not open a dry-run transaction: ") + e.what();
      return out;
    }
    out.ran = true;
    bool skipped_any = false;
    rehearse_steps(session.txn(), steps, txn_forbidden, server_version,
                   copy_payloads, out, skipped_any, execute, on_copy);
    // Always. Nothing a dry run does is ever committed.
    session.rollback();
    return out;
  }

  // Escalates one table to a measured size.
  //
  // Kept out of observe() and out of the planner entirely. pg_table_size() is
  // not a physical read -- it stat()s one file per segment -- but it opens the
  // relation with AccessShareLock, so on a table being rewritten by an ALTER
  // TABLE it waits behind AccessExclusiveLock. Paying that unconditionally
  // would mean the planner's own measurement could block on the thing it is
  // trying to plan around.
  void escalate_size(Observations& obs, const std::string& schema,
                     const std::string& table) {
    ReadSession s(cfg_, std::nullopt, cache_);
    const auto r = s.txn().exec("SELECT JSONB_BUILD_OBJECT("
        "  'size_measured', pg_table_size(c.oid),"
        "  'indexes_size', pg_indexes_size(c.oid),"
        "  'total_size', pg_total_relation_size(c.oid))"
        "  FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace"
        " WHERE n.nspname = $1 AND c.relname = $2",
        pqxx::params{schema, table});
    const auto qualified = schema + "." + table;
    if (!r.empty() && !r[0][0].is_null() && obs.tables.contains(qualified)) {
      const auto measured = json::parse(r[0][0].as<std::string>());
      for (auto it = measured.begin(); it != measured.end(); ++it) {
        obs.tables[qualified][it.key()] = it.value();
      }
    }
  }

 private:
  // A table that has never been vacuumed or analysed reads 0 B from relpages
  // whatever it holds: reported from the field as tables of 5.2, 5.9 and 1.3
  // GB each planned as "size 0 B < 64 MiB ceiling -> plain build", moments
  // after they were loaded. Where the observation counts such leaves, their
  // size is measured and recorded as size_measured, which every reader of the
  // size prefers (table_size_bytes, planner_base.h).
  //
  // Conditional, which is what keeps the lock hazard the comment on
  // kTableObservationSql describes: a table with statistics is never opened.
  template <typename Txn>
  static void measure_unanalysed(Txn& txn, json& t, const std::string& schema,
                                 const std::string& table) {
    if (!t.is_object() || t.value("unanalysed_leaves", 0LL) <= 0) return;
    const auto r = txn.exec(detail::kUnanalysedSizeSql, pqxx::params{schema, table});
    if (r.empty() || r[0][0].is_null()) return;
    t["size_measured"] = r[0][0].template as<long long>();
    t["measured_leaves"] = r[0][1].template as<long long>();
  }

  ConnConfig cfg_;
  ConnectionCache* cache_ = nullptr;
};

}  // namespace pglaswell
