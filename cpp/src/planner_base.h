#pragma once

// The planner's shared vocabulary: TxnClass, Action, Step, Plan, and the small
// rendering helpers every planner family uses.
//
// Split out of planner.h so the per-family planner headers -- planner_dml.h is
// the first -- can be separate translation-unit-sized files without each one
// dragging in the whole planner. planner.h includes this and remains the single
// entry point: plan_migration() lives there and nowhere else.
//
// THIS HEADER MUST NOT INCLUDE PQXX, for the same reason planner.h must not:
// purity is what makes "deterministic" testable. planner_purity_check.cpp
// asserts it for the whole include graph.

#include <algorithm>
#include <cctype>
#include <set>
#include <cstdio>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "config.h"
#include "observations.h"
#include "spec.h"

namespace pglaswell {

// How a step relates to a transaction. This is the direct answer to "DDL is
// transactional, so wrap it" versus "CREATE INDEX CONCURRENTLY cannot run
// inside a transaction block": both are true, and a step has to say which it
// is before the executor can group anything.
enum class TxnClass {
  kRequired,      // must be atomic with its neighbours
  kOptional,      // works either way; joins the current group
  kForbidden,     // must run outside any transaction block
  kOwnTxnPerBatch // the executor owns the boundaries
};

inline const char* to_string(TxnClass c) {
  switch (c) {
    case TxnClass::kRequired: return "txn_required";
    case TxnClass::kOptional: return "txn_optional";
    case TxnClass::kForbidden: return "txn_forbidden";
    case TxnClass::kOwnTxnPerBatch: return "own_txn_per_batch";
  }
  return "unknown";
}

// What the planner concluded about an intent. `satisfied` is a SUCCESS, not a
// shrug: the ledger records it with the observation that justified it, so a
// later reader can tell "we didn't need to" from "we forgot to".
enum class Action { kApply, kSatisfied, kConflict };

inline const char* to_string(Action a) {
  switch (a) {
    case Action::kApply: return "apply";
    case Action::kSatisfied: return "satisfied";
    case Action::kConflict: return "conflict";
  }
  return "unknown";
}

struct Step {
  int ordinal = 0;
  int txn_group = 0;
  std::string kind;
  TxnClass txn_class = TxnClass::kOptional;
  Action action = Action::kApply;
  std::vector<std::string> sql;  // verbatim, as it will be executed
  std::string why;               // the rule that fired, and the reading behind it
  std::string lock;              // the lock this takes, named
  // Forces a transaction boundary before this step even when its class would
  // otherwise let it join the previous group. NOT VALID must commit before
  // VALIDATE runs, or the strong lock is held across the scan regardless.
  bool own_transaction = false;
  json detail = json::object();

  json to_json() const {
    return json{{"ordinal", ordinal},
                {"txnGroup", txn_group},
                {"kind", kind},
                {"txnClass", to_string(txn_class)},
                {"action", to_string(action)},
                {"sql", sql},
                {"why", why},
                {"lock", lock},
                {"detail", detail}};
  }
};

struct Plan {
  bool ok = true;
  std::string spec_id;
  std::string spec_digest;
  std::vector<Step> steps;
  std::vector<std::string> warnings;
  // Warnings built from a reading that moves on its own -- a table's
  // reltuples, which autovacuum rewrites; a scheduled job's last run, which
  // changes every minute; a job someone edited by hand. Shown beside the
  // warnings and NOT hashed into planDigest, for the reason the budget is not:
  // planMigration and startMigration a minute apart would otherwise disagree
  // about a migration that had not changed. Nothing in them decides what runs.
  // Only a module's guard writes them, through a callback that can do nothing
  // else.
  std::vector<std::string> advisories;
  std::vector<std::string> conflicts;
  // Out-of-band actions this migration needs, structured so something can ACT
  // on them rather than read them.
  //
  // A warning tells a person something. A prerequisite tells an agent -- or a
  // skill, or a provisioning script -- what must be true, WHERE, and how to
  // check it. The difference matters because several of these are on a machine
  // pg_laswell is not connected to: a replication slot on the publisher, a
  // package on the host, free space in a tablespace. Prose cannot be acted on
  // reliably; a shape can.
  //
  // Each entry: {kind, target, where, requirement, verify, blocking}.
  // `blocking` says whether the migration fails without it or merely does
  // less than it appears to.
  std::vector<json> prerequisites;
  json budget = json::object();

  json to_json() const {
    json steps_json = json::array();
    for (const auto& s : steps) steps_json.push_back(s.to_json());
    json out{{"ok", ok},
             {"specId", spec_id},
             {"specDigest", spec_digest},
             {"steps", std::move(steps_json)},
             {"warnings", warnings},
             {"conflicts", conflicts},
             {"prerequisites", prerequisites},
             {"modules", modules()},
             {"budget", budget}};
    // Present only when there are some, so a plan without them serialises
    // exactly as it always did.
    if (!advisories.empty()) out["advisories"] = advisories;
    return out;
  }

  // The digest of the plan itself: the determinism receipt. planMigration and
  // startMigration must produce the same one, which is how "what ran is what
  // you were shown" becomes checkable rather than promised.
  //
  // Everything that decides WHAT RUNS is covered: the SQL, each step's why and
  // detail (maintenance_work_mem_mb among them, which is where the executor
  // reads it from), the warnings, the conflicts and the prerequisites.
  //
  // The budget is deliberately NOT covered, and leaving it in was a bug. Half
  // of it is a reading of the server this instant -- current_backends, the free
  // parallel worker slots, and the verdict sentences built from them -- so two
  // identical calls a second apart legitimately disagree, and the receipt
  // failed for a reason that had nothing to do with the migration. Worse, it
  // is disagreement the design EXPECTS: startMigration re-reads capacity
  // precisely because the answer goes stale, so hashing it asserted the one
  // thing the tool is built not to assume. The parts of the budget that do
  // reach execution reach it through a step, and steps are hashed.
  // Readings of the server this instant, which live in a step's detail the way
  // the budget lives at the top. Same argument, one level down: neither of
  // these decides WHAT RUNS, and both change under the plan's feet.
  //
  //   estimated_from  GREATEST(last_vacuum, last_autovacuum, last_analyze,
  //                   last_autoanalyze) -- when some OTHER process last touched
  //                   the statistics. Pure provenance, and autovacuum
  //                   analysing a freshly loaded table is not an event about
  //                   this migration at all.
  //   lock_waiters    how many sessions are queued on the relation right now.
  //                   A number that is stale before it is printed, and the
  //                   executor re-reads it precisely because it goes stale.
  //
  // Both are still SHOWN. They are worth reading and worthless to hash, which
  // is the whole distinction the budget already drew.
  static constexpr const char* kObservedDetailKeys[] = {"estimated_from",
                                                        "lock_waiters"};

  // Which vendor modules the binary that produced this plan was built with.
  // "" is a PostgreSQL-only build.
  //
  // RECORDED, so `laswell.job.plan` says which capabilities applied a
  // migration -- otherwise "what ran" is under-specified in the one place this
  // project treats as authoritative.
  //
  // NOT HASHED, and the reason is specific rather than convenient. A module can
  // change a plan in exactly two ways, and neither needs the set in the digest:
  //
  //   - by refusing it, or by not knowing a kind (a fatal refusal of the whole
  //     file). Then there is no plan to digest.
  //   - through a READING core interprets -- today, which column row-locking
  //     batches on a table must be confined to. Then core emits different
  //     statements, so the digest differs already, and the step names the
  //     reading (`confined_by`).
  //
  // Everything else plans identically with or without the module, and that is
  // tested. Hashing the set would change every existing digest and make two
  // builds disagree about specs they handle statement-for-statement the same,
  // while telling a reader nothing the statements do not.
  //
  // This used to say "the module set does not change a single statement". It
  // stopped being true on 2026-09-22, when core's backfill began reading
  // confinement from a module so that one repository could run on plain
  // PostgreSQL and on Citus alike -- see modules/README.md, THE RULE.
  static json modules() {
#ifdef PGLASWELL_MODULE_SET
    const std::string set = PGLASWELL_MODULE_SET;
#else
    const std::string set;
#endif
    json out = json::array();
    std::string cur;
    for (const char c : set) {
      if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
      else cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
  }

  std::string digest() const {
    json d = to_json();
    d.erase("budget");
    d.erase("modules");
    d.erase("advisories");
    if (d.contains("steps")) {
      for (auto& step : d["steps"]) {
        if (!step.contains("detail") || !step["detail"].is_object()) continue;
        for (const char* key : kObservedDetailKeys) step["detail"].erase(key);
      }
    }
    return digest_hex(d);
  }

  std::string render() const;
};

// The maintenance_work_mem an index build runs with, in bytes, given what it
// wants (0: no particular need). One rule, used by core to decide and by a
// module's guard to advise, so the two cannot disagree:
//   - a configured ceiling: its per-step share, always -- the operator decided;
//   - otherwise, a build that wants more than the server's setting is raised
//     toward it, up to the limit deduced from shared_buffers
//     (derivedCeilingMb), never below the server's own setting;
//   - otherwise, the server's setting.
inline long long index_build_mwm_bytes(const json& budget, long long wanted) {
  const auto m = budget.value("maintenanceWorkMem", json::object());
  const long long per_step = m.value("perStepMb", 0LL) * 1024 * 1024;
  if (per_step > 0) return per_step;
  const long long server = m.value("serverDefaultKb", 0LL) * 1024;
  const long long limit = m.value("derivedCeilingMb", 0LL) * 1024 * 1024;
  if (wanted > server && limit > server) return std::min(wanted, limit);
  return server;
}

// A module's answer to the second question core asks of one (the first is in
// planner_dml.h, about row locking): how may an index be built and dropped on
// this table? Facts, not SQL -- core decides what to emit from them, and the
// step names the module that answered (`index_build_by`).
//
//   concurrent        CREATE/DROP INDEX CONCURRENTLY works here at all.
//   per_part_option   a storage parameter, namespaced and already validated,
//                     that makes CREATE INDEX build one part of the table at a
//                     time, each in its own transaction -- "" when there is
//                     none. Never stored with the index.
//   per_part_unique   whether that option accepts a UNIQUE index.
//   size_bytes, rows  the data an index build reads, when the relation's own
//                     relpages/reltuples do not hold it; -1 when they do.
//   scope             what "the table" is for its locks, in words, for the
//                     lock text: "public.m and each of its 15 chunks".
//   memory_wanted     bytes this build would like in maintenance_work_mem
//                     (an HNSW graph), or 0; see index_build_mwm_bytes.
//   memory_per_row    the same as a rate, for a module that knows what a row
//                     costs and not how many there are -- on a table whose
//                     rows another module counts (a hypertable, a distributed
//                     table), core multiplies by that module's `rows`.
//   memory_by         set by core: the module the memory request came from.
//
// Every module is asked and the answers are MERGED (planner.h, index_traits):
// each of these is a separate question, and one table can be a hypertable with
// a vector column, where two modules each know half.
// One relation that holds part of a table's rows, and the indexes on it:
// name -> valid.
struct IndexPart {
  std::string relation;                // schema.name
  std::map<std::string, bool> indexes;
};

//   parts             the relations that hold the rows, when an index can be
//                     built CONCURRENTLY on each of them by itself and an
//                     index ON ONLY the parent then covers the parts created
//                     later and counts those built by hand as its own. Empty
//                     when that is not so, or has not been measured to be so.
struct IndexTraits {
  bool answered = false;
  std::vector<IndexPart> parts;
  bool concurrent = true;
  std::string per_part_option;
  bool per_part_unique = false;
  long long size_bytes = -1;
  long long rows = -1;
  std::string scope;
  long long memory_wanted = 0;
  long long memory_per_row = 0;
  std::string memory_by;
};

// What a module tells core about validating a constraint on one table. Facts
// only, as IndexTraits is: core decides the recipe and writes every statement.
//
//   separate_validation  whether VALIDATE CONSTRAINT works here. Where it does
//                        not, NOT VALID followed by VALIDATE would commit the
//                        first step and fail on the second, so core validates
//                        in the statement that adds the constraint instead and
//                        says what that lock costs.
//   reason               the vendor's refusal, in its own words.
//   size_bytes, rows     the data that validation reads; -1 when unknown.
//   scope                what "the table" is for its locks, in words.
struct ConstraintTraits {
  bool answered = false;
  bool separate_validation = true;
  std::string reason;
  long long size_bytes = -1;
  long long rows = -1;
  std::string scope;
};

namespace detail {

// Records an out-of-band prerequisite. Every field is required because a
// half-filled one is worse than none: a skill that cannot tell WHERE to act, or
// how to check whether it already did, will act on the wrong machine or twice.
inline void require_out_of_band(Plan& plan, const std::string& kind,
                                const std::string& target,
                                const std::string& where,
                                const std::string& requirement,
                                const std::string& verify, bool blocking) {
  plan.prerequisites.push_back(json{{"kind", kind},
                                    {"target", target},
                                    {"where", where},
                                    {"requirement", requirement},
                                    {"verify", verify},
                                    {"blocking", blocking}});
}

inline std::string human_bytes(long long b) {
  const char* units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
  double v = static_cast<double>(b);
  int u = 0;
  while (v >= 1024.0 && u < 4) {
    v /= 1024.0;
    ++u;
  }
  char buf[64];
  std::snprintf(buf, sizeof(buf), (u == 0 ? "%.0f %s" : "%.1f %s"), v, units[u]);
  return buf;
}

inline std::string quote_literal(const std::string& s) {
  std::string out = "'";
  for (const char c : s) {
    if (c == '\'') out += '\'';
    out += c;
  }
  out += "'";
  return out;
}

// Always quotes, rather than quoting only when it looks necessary.
//
// A role or column named "user", "order" or "Select" is a reserved word or is
// case-folded, and deciding case by case needs PostgreSQL's own keyword list.
// Unconditional quoting is correct for every identifier PostgreSQL will hand
// back to us, because what comes out of the catalog is the real name.
inline std::string quote_identifier(const std::string& s) {
  std::string out = "\"";
  for (const char c : s) {
    if (c == '"') out += '"';
    out += c;
  }
  out += "\"";
  return out;
}

// A raw "schema.table" observation key, rendered for SQL as "schema"."table".
//
// The two forms have to stay separate and this is the seam between them.
// `Intent::qualified_table()` is the key the observations map, the repository's
// concurrency grouping and the executor's advisory locks all agree on, so it
// must stay exactly as it is; SQL needs the same name quoted. Passing the key
// straight into a statement is what broke on a schema or table whose name is a
// reserved word -- measured on 18.6, "CREATE TABLE user.order" and even
// "SELECT ... FROM user.order" are syntax errors, while every identifier
// PostgreSQL hands back is safe once quoted.
//
// Splitting on the first dot is exact rather than approximate: require_identifier
// permits only [a-z0-9_], so neither half can contain one.
inline std::string quote_qualified(const std::string& qualified) {
  const auto dot = qualified.find('.');
  if (dot == std::string::npos) return quote_identifier(qualified);
  return quote_identifier(qualified.substr(0, dot)) + "." +
         quote_identifier(qualified.substr(dot + 1));
}

inline std::string join(const std::vector<std::string>& v, const char* sep) {
  std::string out;
  for (std::size_t i = 0; i < v.size(); ++i) {
    if (i != 0) out += sep;
    out += v[i];
  }
  return out;
}

// The connection budget (spike S12): one blocked query pins exactly one
// connection, so T_exhaust = headroom / arrival_rate. The ceiling that matters
// is the APPLICATION's pool, which is invisible from the server -- so when it
// is not configured, say so rather than substituting max_connections and
// pretending the number means what it does not.
inline json compute_budget(const Observations& obs, const ExecutorConfig& cfg) {
  const int max_conn = obs.server.value("max_connections", 0);
  const int reserved = obs.server.value("reserved_connections", 0);
  const int current = obs.server.value("current_backends", 0);
  const int server_headroom = std::max(0, max_conn - reserved - current);

  json b{{"serverMaxConnections", max_conn},
         {"serverHeadroom", server_headroom},
         {"appPoolSize", cfg.app_pool_size},
         {"appStatementTimeoutMs", cfg.app_statement_timeout_ms},
         {"safetyPercent", cfg.safety_percent}};

  // A distributed topology makes this arithmetic wrong in a direction that
  // matters: the coordinator's headroom is not the cluster's. One coordinator
  // session fans out to every worker, up to the adaptive pool size EACH, so the
  // real ceiling is a worker's max_connections divided by that fan-out -- and
  // the coordinator cannot see a worker's max_connections at all.
  //
  // Stated rather than computed, which is the whole rule this file is written
  // under: a number that looks derived and is not is worse than an admission.
  // The budget is outside planDigest, so saying this changes no receipt.
  const auto& citus = obs.extension("citus");
  if (!citus.empty()) {
    const int workers = citus.value("worker_count", 0);
    const auto settings = citus.value("settings", json::object());
    const auto pool = settings.value("max_adaptive_executor_pool_size", "");
    // citus.multi_shard_modify_mode, READ rather than inherited unremarked: a
    // plan whose connection use depends on a session setting it never names is
    // not a function of the specification and the reading. Measured on Citus 13
    // with a multi-shard UPDATE, counting one session's connections on ONE
    // worker (pool size 16):
    //
    //   parallel,   fast shard tasks   1   -- the adaptive executor's slow start
    //                                         opens more only when tasks linger
    //   parallel,   slow shard tasks   6
    //   sequential, either             1
    //
    // So "sequential" is a guaranteed 1 and "parallel" is an upper bound that
    // depends on how long each shard's work takes -- which is why this states
    // the bound and the mode rather than computing a single number.
    const auto mode = settings.value("multi_shard_modify_mode", "");
    b["topology"] = "citus";
    b["workerCount"] = workers;
    b["multiShardModifyMode"] = mode.empty() ? json() : json(mode);
    if (mode == "sequential") {
      b["workerFanOutPerSession"] = 1;
      b["workerFanOutBasis"] =
          "citus.multi_shard_modify_mode is sequential: one connection per "
          "worker, whatever the pool size";
    } else {
      b["workerFanOutPerSession"] = pool.empty() ? json() : json(pool);
      b["workerFanOutBasis"] =
          "an UPPER BOUND under multi_shard_modify_mode " +
          (mode.empty() ? std::string("(not readable)") : mode) +
          ": the adaptive executor opens further connections only while shard "
          "tasks run long -- measured, 1 per worker for fast tasks and 6 of a "
          "possible 16 for slow ones";
    }
    // PACING ON A DISTRIBUTED TABLE, stated rather than silently reused. The
    // constants -- batch_rows, commit_interval_ms, batch_cap_rows -- were
    // derived on single-node PostgreSQL. What changes on Citus is the COMMIT,
    // and it is not the same for every batch. Measured with
    // citus.log_remote_commands:
    //
    //   a batch confined to one shard (every grouped walk)  plain COMMIT
    //   a batch spanning shards                             PREPARE TRANSACTION
    //                                                       + COMMIT PREPARED
    //
    // So a grouped walk paces exactly as it does on one node. A batch spanning
    // shards -- update_rows, insert_rows or delete_rows by values on a
    // distributed table -- is a two-phase commit, and if this process dies
    // between the phases, the prepared transactions keep their locks on the
    // workers until Citus's own recovery resolves them.
    const auto recover = settings.value("recover_2pc_interval", "");
    b["pacingBasis"] =
        "batch_rows, commit_interval_ms and batch_cap_rows were derived on "
        "single-node PostgreSQL. A grouped walk commits on one worker (measured: "
        "plain COMMIT), so it paces the same here. A batch spanning shards commits "
        "in two phases across workers (measured: PREPARE TRANSACTION), which the "
        "constants were not measured against; if pg_laswell dies between the "
        "phases, the prepared transactions hold their locks on the workers until "
        "Citus resolves them, every citus.recover_2pc_interval (" +
        (recover.empty() ? std::string("not readable") : recover) + ").";
    b["caveatTopology"] =
        "This headroom is the COORDINATOR's. On Citus one session opens up to "
        "citus.max_adaptive_executor_pool_size connections to each of " +
        std::to_string(workers) +
        " workers, so the binding limit is a worker's own max_connections "
        "divided by that fan-out -- and a worker's max_connections is not "
        "readable from here. Treat the number below as an upper bound on what "
        "the coordinator will allow, not on what the cluster will survive.";
  }

  if (cfg.app_pool_size > 0) {
    b["effectiveHeadroom"] = std::min(server_headroom, cfg.app_pool_size);
    b["headroomSource"] = "app_pool_size";
  } else {
    b["effectiveHeadroom"] = server_headroom;
    b["headroomSource"] = "max_connections";
    b["caveat"] =
        "app_pool_size is not configured, so this is the server's ceiling, not "
        "the application's. An application collapses when its own pool fills, "
        "which usually happens first and is invisible from here.";
  }

  // Worker capacity, which is what actually limits concurrent migrations --
  // and it is a server-side limit, not a client one. The migrations run inside
  // PostgreSQL; this process contributes three connections and a poll loop per
  // job, so the machine pg_laswell runs on is very nearly irrelevant to how
  // many can run at once.
  const int max_workers = obs.server.value("max_parallel_workers", 0);
  const int max_maint = obs.server.value("max_parallel_maintenance_workers", 0);
  const int workers_busy = obs.server.value("parallel_workers_active", 0);
  const int jobs = std::max(1, cfg.max_concurrent_jobs);
  json w{{"maxParallelWorkers", max_workers},
         {"maxParallelMaintenanceWorkers", max_maint},
         {"maxWorkerProcesses", obs.server.value("max_worker_processes", 0)},
         {"parallelWorkersActive", workers_busy},
         {"parallelWorkersFree", std::max(0, max_workers - workers_busy)},
         {"maxConcurrentJobs", jobs},
         // The statement ceiling, reported whether or not it is set, because
         // "no ceiling" is a reading an operator should be able to see rather
         // than infer from a missing key.
         {"maxConcurrentOperations", cfg.max_concurrent_operations},
         {"operationsCeiling",
          cfg.max_concurrent_operations > 0
              ? "at most " + std::to_string(cfg.max_concurrent_operations) +
                    " migration statement(s) in flight at once across every "
                    "job this process runs"
              : std::string(
                    "not declared, so statements are bounded only by "
                    "max_concurrent_jobs -- each job runs one statement at a "
                    "time")}};
  if (cfg.host_vcpus > 0) {
    w["hostVcpus"] = cfg.host_vcpus;
    w["hostVcpusSource"] = "configuration -- declared by an operator";
  } else {
    w["hostVcpusSource"] =
        "not declared. PostgreSQL exposes no CPU count in SQL -- the only "
        "cpu-named settings are planner cost constants -- so this is "
        "configuration or nothing, never a guess.";
  }

  // The verdict, with the number that decided it. A bare boolean would make
  // the caller guess at the reason, and the reason is the useful half.
  const int connections_per_job = 3;
  const int free = b.value("effectiveHeadroom", 0);
  if (free < connections_per_job) {
    w["canStartAnotherJob"] = false;
    w["verdict"] = "no: " + std::to_string(free) +
                   " connection(s) free and a job needs " +
                   std::to_string(connections_per_job) +
                   " (worker, observer, coordination)";
  } else if (max_workers > 0 && workers_busy >= max_workers) {
    // Not a refusal: a job with no index build does not need a worker slot.
    w["canStartAnotherJob"] = true;
    w["verdict"] = "yes, but all " + std::to_string(max_workers) +
                   " parallel worker slots are in use -- an index build in the "
                   "new job will run single-threaded, and silently, so any "
                   "duration estimated from a measured build will be wrong";
  } else {
    w["canStartAnotherJob"] = true;
    w["verdict"] = "yes: " + std::to_string(free) + " connection(s) and " +
                   std::to_string(std::max(0, max_workers - workers_busy)) +
                   " parallel worker slot(s) free";
  }
  if (jobs > 1 && max_workers > 0 && jobs > max_workers) {
    w["note"] = "max_concurrent_jobs is " + std::to_string(jobs) +
                " and the server has " + std::to_string(max_workers) +
                " parallel worker slots in total, so concurrent index builds "
                "will contend for them regardless of how many jobs are "
                "allowed. Worker slots run out long before connections do.";
  }
  b["workers"] = w;

  // maintenance_work_mem, divided by the job count.
  //
  // PostgreSQL applies it as a limit per OPERATION, not as a budget across
  // them -- and, checked in the documentation rather than assumed, NOT per
  // parallel worker: "parallel utility commands treat the resource limit
  // maintenance_work_mem as a limit to be applied to the entire utility
  // command, regardless of the number of parallel worker processes". So a
  // parallel build does not multiply it and an estimate assuming otherwise
  // would be three times too pessimistic.
  //
  // What DOES multiply it is concurrency, and the documentation's own
  // justification for setting it high is the assumption concurrent migrations
  // void: "an installation normally doesn't have many of them running
  // concurrently". Thirty-two jobs is precisely that, so the configured
  // ceiling is divided by how many may run at once.
  if (cfg.maintenance_work_mem_mb > 0) {
    const int per_job = std::max(1, cfg.maintenance_work_mem_mb / jobs);
    b["maintenanceWorkMem"] =
        json{{"configuredCeilingMb", cfg.maintenance_work_mem_mb},
             {"perStepMb", per_job},
             {"serverDefaultKb", obs.server.value("maintenance_work_mem_kb", 0)},
             {"why", "the ceiling divided by max_concurrent_jobs (" +
                         std::to_string(jobs) +
                         "), because PostgreSQL limits it per operation and "
                         "not across concurrent ones"}};
  } else {
    // No ceiling configured: nothing is raised by default. One exception is
    // allowed, for a build that SAYS how much it needs (IndexTraits::
    // memory_wanted_bytes -- an HNSW graph): it may be raised toward that,
    // up to a limit DEDUCED from shared_buffers. PostgreSQL's documentation
    // suggests shared_buffers of about 25% of a dedicated server's memory, so
    // shared_buffers is the one figure on every server that says how big it
    // is; holding all concurrent builds together to one more shared_buffers
    // keeps them near another quarter. A deduction, stated as one: an
    // untuned server (128MB) gets a small limit, which is the safe side.
    const long long sb = obs.server.value("shared_buffers_bytes", 0LL);
    const long long derived = sb > 0 ? sb / (1024 * 1024) / jobs : 0;
    b["maintenanceWorkMem"] =
        json{{"perStepMb", 0},
             {"derivedCeilingMb", derived},
             {"derivedFrom", "shared_buffers " + std::to_string(sb / (1024 * 1024)) +
                                 "MB divided by max_concurrent_jobs (" +
                                 std::to_string(jobs) + ")"},
             {"serverDefaultKb", obs.server.value("maintenance_work_mem_kb", 0)},
             {"why", "maintenance_work_mem_mb is not configured, so the "
                     "server's own setting is left alone -- except for a build "
                     "that says how much it needs (an HNSW graph), which is "
                     "raised toward that up to derivedCeilingMb. The host's "
                     "free memory is not visible from SQL, so that limit is "
                     "deduced from shared_buffers rather than measured; "
                     "configure maintenance_work_mem_mb to decide it instead."}};
  }
  return b;
}

// The built-in types a period cannot be, and that GiST indexes only through
// btree_gist. Used where there is no catalog to ask -- a create_table declares
// its columns as text -- and only to refuse what is certain: a type not listed
// is left to the server.
inline bool known_scalar_type(std::string type) {
  for (auto& c : type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const auto paren = type.find('(');
  if (paren != std::string::npos) type = type.substr(0, paren);
  while (!type.empty() && type.back() == ' ') type.pop_back();
  static const std::set<std::string> kScalars = {
      "smallint", "integer", "bigint", "int2", "int4", "int8", "int", "text",
      "character varying", "varchar", "character", "char", "bpchar", "date",
      "timestamp", "timestamptz", "timestamp without time zone",
      "timestamp with time zone", "time", "timetz", "time without time zone",
      "time with time zone", "interval", "uuid", "numeric", "decimal", "boolean",
      "bool", "real", "double precision", "float4", "float8", "oid", "money",
      "bytea", "macaddr", "macaddr8"};
  return kScalars.count(type) > 0;
}

// What a step left out of the dry run says when it is not the scan of a split
// recipe but a statement that reads or rewrites the whole table itself.
inline constexpr const char* kHeavyNotRehearsed =
    "it reads or rewrites the whole table under a lock that blocks writes, and "
    "the dry run would do that to the live table and hold the lock until its "
    "final rollback. What it would refuse is found when the job reaches this "
    "step";

}  // namespace detail

// A statement the dry run cannot run -- a build outside a transaction, or one
// that would hold the table for its whole length -- still has a definition the
// server can be asked about. The dry run makes an EMPTY temporary copy of the
// table (LIKE) inside its transaction and runs `sql` against that, where
// `sql` names the copy as kEmptyCopy. Measured on 18.6: on a 269 MB table a
// wrong operator class, a function that does not exist, a predicate that does
// not type-check, a volatile expression, an unknown storage parameter and a
// unique hash index were each planned as fine and first refused by the job;
// the copy refuses each in 2 ms, under AccessShareLock on the table, and GIN,
// GiST and HNSW with it. It tries neither the rows nor the time the build
// takes: the step stays unverified, and says how far it was checked.
namespace detail {
inline constexpr const char* kEmptyCopy = "pg_temp.laswell_shape";
}
inline void check_on_empty_copy(Step& step, const std::string& of_sql_rel,
                                const std::string& sql) {
  if (!step.detail.contains("rehearse_on_copy")) step.detail["rehearse_on_copy"] = json::array();
  step.detail["rehearse_on_copy"].push_back(json{{"of", of_sql_rel}, {"sql", sql}});
}

// The size of a table as every decision reads it: measured where the
// observation had to measure (a table or a leaf with no statistics, whose
// relpages says 0 whatever it holds -- catalog.h, measure_unanalysed), and the
// estimate otherwise. One reading, so that an index build, a constraint and a
// module cannot disagree about the same table.
inline long long table_size_bytes(const json& t) {
  return t.value("size_measured", t.value("size_estimate", 0LL));
}

// A step the dry run must not execute. `leaves_gap` says that later steps may
// need what this one would have made: they are then reported as depending on a
// step that was not rehearsed, not as failures of their own.
inline void do_not_rehearse(Step& step, const std::string& why, bool leaves_gap) {
  step.detail["not_rehearsed"] = why;
  step.detail["not_rehearsed_leaves_gap"] = leaves_gap;
}

// A step NO rehearsal can run, the chain included: it needs what a step that
// cannot run in a transaction would have made. The chain runs a step that is
// only marked not_rehearsed -- it is for a restored copy, and runs the scans --
// but it cannot make a concurrent build either, so a step that attaches what
// that build makes would fail there for a reason the rehearsal created.
// Rehearsed as nothing, listed as not checkable, and leaving no gap: nothing
// after it needs it.
inline void never_rehearse(Step& step, const std::string& why) {
  do_not_rehearse(step, why, /*leaves_gap=*/false);
  step.detail["never_rehearsed"] = true;
}

}  // namespace pglaswell
