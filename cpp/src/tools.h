#pragma once

// The MCP tool set.
//
// Declared once, in one vector. tools/list and dispatch are both derived from
// it, so forgetting to register a tool is not possible: the entry IS the
// registration.
//
// Phase 3.5 ships the four that execute nothing:
//
//   checkPrivileges  what this role can actually do here
//   getSpecDigest    the canonical bytes to sign, and their digest
//   validateSpec     parse, both trust gates, and the ledger's state
//   planMigration    measure, plan, and show which reading decided each choice
//
// startMigration, jobStatus and cancelJob arrive with the executor in phase 4.

#include <memory>
#include <chrono>
#include <string>

#include <nlohmann/json.hpp>

#include "catalog.h"
#include "config.h"
#include "executor.h"
#include "jobs.h"
#include "ledger.h"
#include "planner.h"
#include "repository.h"
#include "server.h"
#include "spec.h"
#include "trust.h"

namespace pglaswell {

// The module set a binary was BUILT with, as a line for --version, or empty.
//
// A vendor module is a compile-time choice, which means two binaries with the
// same version string can accept different kinds. Without this, the only way to
// tell them apart is to feed one a spec and see whether it refuses -- and the
// likeliest place to do that is a cluster. Printed only when non-empty, so a
// stock PostgreSQL-only build says exactly what it has always said.
inline std::string module_banner() {
#ifdef PGLASWELL_MODULE_SET
  const std::string set = PGLASWELL_MODULE_SET;
  if (!set.empty()) return "modules: " + set + "\n";
#endif
  return {};
}


// Everything a tool needs to answer. Held by the server and handed to each
// invocation, so a tool body reaches for its dependencies rather than
// constructing them.
struct ToolContext {
  Registry registry;
  ConnectionCache* cache = nullptr;
  JobRegistry* jobs = nullptr;
  // One per connection: a job is watched by an observer attached to the
  // database it is running in, or it is not watched at all.
  ObserverPool* observers = nullptr;

  const ConnConfig& connection(const json& args) const {
    const auto name = args.value("connection", registry.default_name());
    if (name.empty()) {
      throw ConfigError(
          "no connection is configured; pass a conninfo argument, set "
          "DATABASE_URL, or use --config");
    }
    return registry.get(name);
  }
};

namespace detail {

// A tool argument that names a connection. Added to every tool's schema in one
// place rather than repeated per tool.
inline json connection_property() {
  return json{{"connection",
               {{"type", "string"},
                {"description",
                 "name of a configured connection; defaults to the first in "
                 "the registry"}}}};
}

inline json spec_property() {
  return json{{"spec",
               {{"type", "object"},
                {"description",
                 "the migration specification, as a JSON object"}}}};
}

// Turns a SpecError into the {error, hint} shape every failure here takes. The
// hint names the exact thing to change; a hint that does not is not a hint.
inline json spec_error_payload(const SpecError& e) {
  return json{{"error", e.what()}, {"hint", e.hint()}};
}

}  // namespace detail

// --- checkPrivileges -------------------------------------------------------
//
// Worth calling first against an unfamiliar connection. A privilege-filtered
// answer is easy to mistake for an empty one, and this project has a sharper
// version of that problem than pg_licht does: a role that cannot see other
// backends' identities still sees their ungranted locks, so pacing works while
// the reported waiter is anonymous. That is `degraded`, not `denied`, and
// saying so is the whole point of the tool.
// The ledger part is asked by OID (session.h): by name, every one of these
// raised "permission denied for schema laswell" for a role without USAGE on the
// schema -- so the tool meant to say "this role cannot use the ledger" failed
// instead of saying it. A table privilege without the schema's USAGE is not
// one the role can use, so both are required for true -- except for
// canWriteTrustedKey, which reports the table privilege alone: it feeds the
// "can grant itself trust" warning, and one GRANT USAGE would complete it.
inline std::string check_privileges_sql() {
  const auto tk = laswell_relation_oid_sql("trusted_key");
  const auto job = laswell_relation_oid_sql("job");
  const std::string usage = kLaswellSchemaUsableSql;
  return R"SQL(
SELECT JSONB_BUILD_OBJECT(
  'role', current_user,
  'isSuperuser', (SELECT usesuper FROM pg_user WHERE usename = current_user),
  'memberOf', JSONB_BUILD_OBJECT(
     'pg_monitor',        pg_has_role(current_user, 'pg_monitor', 'MEMBER'),
     'pg_read_all_stats', pg_has_role(current_user, 'pg_read_all_stats', 'MEMBER')),
  'ledger', JSONB_BUILD_OBJECT(
     'schemaPresent', )SQL" + tk + R"SQL( IS NOT NULL,
     'schemaUsable', )SQL" + usage + R"SQL(,
     'canReadTrustedKey', CASE WHEN )SQL" + tk + R"SQL( IS NULL THEN NULL
        ELSE )SQL" + usage + R"SQL( AND has_table_privilege()SQL" + tk + R"SQL(, 'SELECT') END,
     'canWriteTrustedKey', CASE WHEN )SQL" + tk + R"SQL( IS NULL THEN NULL
        ELSE has_table_privilege()SQL" + tk + R"SQL(, 'INSERT') END,
     'canWriteJob', CASE WHEN )SQL" + job + R"SQL( IS NULL THEN NULL
        ELSE )SQL" + usage + R"SQL( AND has_table_privilege()SQL" + job + R"SQL(, 'INSERT') END),
  'isStandby', pg_is_in_recovery()
)
)SQL";
}

inline json check_privileges(ToolContext& ctx, const json& args) {
  const auto& cfg = ctx.connection(args);
  ReadSession s(cfg, std::nullopt, ctx.cache, 2000);
  const auto r = s.txn().exec(check_privileges_sql());
  json out = json::parse(r[0][0].as<std::string>());
  out["serverVersion"] = s.server_version();

  json notes = json::array();
  if (!out["memberOf"].value("pg_read_all_stats", false) &&
      !out.value("isSuperuser", false)) {
    notes.push_back(
        "degraded: without pg_read_all_stats this role cannot see other "
        "backends' query text or application_name. Lock waiters are still "
        "counted -- pg_locks and pg_blocking_pids() are visible to any role -- "
        "so pacing works, but a waiter will be reported anonymously. Do not "
        "read that as 'nobody is waiting'.");
  }
  if (out["ledger"].value("schemaPresent", false) &&
      !out["ledger"].value("schemaUsable", false)) {
    notes.push_back(
        "denied: the ledger is installed, but this role has no USAGE on the "
        "laswell schema, so it can neither read what was applied nor record a "
        "migration. bootstrap.sql grants the ledger to the role named in "
        "laswell_role; re-run it with -v laswell_role=" +
        out.value("role", std::string("<this role>")) + ", or apply as that role.");
  }
  if (out["ledger"].value("schemaPresent", false) &&
      out["ledger"].value("canWriteTrustedKey", false)) {
    notes.push_back(
        "warning: this role can INSERT into laswell.trusted_key, so it can "
        "grant itself trust. The trust gate is only as strong as that "
        "privilege boundary -- run bootstrap.sql as a different role, and "
        "REVOKE INSERT, UPDATE, DELETE ON laswell.trusted_key from this one.");
  }
  if (out.value("isStandby", false)) {
    notes.push_back(
        "denied: this connection is a standby. pg_laswell will not apply a "
        "migration to a replica.");
  }
  out["notes"] = notes;
  return out;
}

// --- getSpecDigest ---------------------------------------------------------
//
// Emits exactly the bytes that will be verified, so an author signs the thing
// that will actually be checked rather than a re-serialisation of it. This
// binary never signs; the private key stays out of the process.
inline json get_spec_digest(ToolContext&, const json& args) {
  if (!args.contains("spec") || !args["spec"].is_object()) {
    return json{{"error", "getSpecDigest needs a \"spec\" object"},
                {"hint", "Pass the specification document as the spec argument."}};
  }
  try {
    const auto spec = parse_spec(args["spec"]);
    return json{
        {"specId", spec.id},
        {"digest", spec.digest},
        {"canonicalBytes", spec.canonical_bytes},
        {"signWith",
         "openssl pkeyutl -sign -inkey <key>.pem -rawin -in <canonical bytes "
         "written to a file> | base64 -w0"},
        {"note",
         "Sign these bytes exactly. They are the RFC 8785 canonical form of "
         "the signed projection, so reformatting the spec file afterwards does "
         "not invalidate the signature -- but re-serialising through a "
         "different canonicaliser might."}};
  } catch (const SpecError& e) {
    return detail::spec_error_payload(e);
  }
}

// --- validateSpec ----------------------------------------------------------
inline json validate_spec(ToolContext& ctx, const json& args) {
  if (!args.contains("spec") || !args["spec"].is_object()) {
    return json{{"error", "validateSpec needs a \"spec\" object"},
                {"hint", "Pass the specification document as the spec argument."}};
  }

  Spec spec;
  try {
    spec = parse_spec(args["spec"]);
  } catch (const SpecError& e) {
    return detail::spec_error_payload(e);
  }

  json out{{"specId", spec.id},
           {"digest", spec.digest},
           {"description", spec.description},
           {"intentCount", spec.intents.size()}};

  // Gate 1: the local policy. Fails offline, before a connection is opened, so
  // a wrong-environment mistake costs a millisecond rather than a round trip.
  const auto gate1 = verify_against_policy(ctx.registry.trust(),
                                           spec.canonical_bytes, spec.signatures);
  out["clientTrust"] = json{{"accepted", gate1.verified},
                            {"configured", !gate1.not_configured},
                            {"keyId", gate1.key_id},
                            {"label", gate1.label}};
  if (!gate1.verified) out["clientTrust"]["reason"] = gate1.reason;

  const auto& cfg = ctx.connection(args);
  Ledger ledger(cfg, ctx.cache);
  const auto st = ledger.status();
  out["ledger"] = st.to_json();

  // Only a missing or wrong-version ledger short-circuits: in those cases
  // nothing can be said about the signer, and saying something anyway would be
  // a guess. An empty trusted-key set is NOT one of these -- it is a trust
  // answer, and gate 2 below reports it as one.
  if (!st.usable) {
    out["accepted"] = false;
    out["error"] = st.error;
    out["hint"] = st.hint;
    return out;
  }

  // Gate 2: the database. Authoritative, because it survives a wrong, stale or
  // permissive copy of anyone's config, and because it verifies against the
  // key bytes stored here rather than the ones the client offered.
  const auto gate2 = ledger.verify_signer(spec);
  out["databaseTrust"] = json{{"accepted", gate2.verified},
                              {"keyId", gate2.key_id},
                              {"label", gate2.label}};
  if (!gate2.verified) out["databaseTrust"]["reason"] = gate2.reason;

  // An unconfigured local policy is not a refusal: gate 2 decides.
  out["accepted"] = (gate1.verified || gate1.not_configured) && gate2.verified;
  if (!out["accepted"]) {
    out["error"] = gate2.verified ? gate1.reason : gate2.reason;
    out["hint"] =
        gate2.verified
            ? "This machine's laswell.ini does not accept that key. Add it to "
              "[trust] accept, with a matching [key <id>] section."
            : (st.hint.empty()
                   ? "The target database does not trust that signer. Trust is "
                     "granted in laswell.trusted_key by a privileged role, "
                     "deliberately not by pg_laswell."
                   : st.hint);
  }
  return out;
}

// --- planMigration ---------------------------------------------------------
//
// Measures, plans, and executes NOTHING. planMigration and startMigration share
// this entire path, so what startMigration runs is byte-identically what this
// showed -- asserted by comparing planDigest.
namespace detail {

// Both trust gates, or null when both pass: this machine's [trust] policy, then
// the target database's laswell.trusted_key. Shared by every path that plans, so
// a rehearsal refuses exactly what a plan refuses.
inline json trust_gates(ToolContext& ctx, const Spec& spec, const ConnConfig& cfg) {
  const auto gate1 = verify_against_policy(ctx.registry.trust(),
                                           spec.canonical_bytes, spec.signatures);
  if (!gate1.verified && !gate1.not_configured) {
    return json{{"error", "the spec is not accepted by this machine: " + gate1.reason},
                {"hint",
                 "Add the key to [trust] accept in laswell.ini, or pass "
                 "skipTrustChecks to plan an unsigned draft. A plan produced "
                 "with skipTrustChecks can never be executed."}};
  }
  Ledger ledger(cfg, ctx.cache);
  const auto gate2 = ledger.verify_signer(spec);
  if (!gate2.verified) {
    return json{{"error", "the target database does not accept this spec: " + gate2.reason},
                {"hint",
                 "Trust is granted in laswell.trusted_key by a privileged "
                 "role. Call validateSpec for the full picture."}};
  }
  return json(nullptr);
}

// What a spec must have observed before it can be planned.
// Observe only the tables the spec names. Nothing else is measured, so the
// reading cannot be blamed on a table the change does not touch.
// What to measure comes from conflict_keys(), the same function the
// repository groups by and the executor locks on.
//
// Deriving it from in.table() alone was wrong, and wrong silently: an intent
// that names a second relation somewhere other than "table" -- the candidate
// in attach_partition, the view in replace_view, the referenced table in
// add_foreign_key -- never had that relation observed, so the planner saw it
// as absent. attach_partition refused every time it was used for real; the
// end-to-end test had passed the child explicitly and hidden it.
inline void observation_targets(const Spec& spec, std::vector<std::string>& schemas,
                                std::vector<std::string>& tables,
                                std::vector<std::string>& object_keys) {
  std::set<std::string> seen;
  for (const auto& in : spec.intents) {
    for (const auto& key : conflict_keys(in)) {
      if (!seen.insert(key).second) continue;
      const auto colon = key.find(':');
      if (colon != std::string::npos) {
        object_keys.push_back(key);   // "type:...", "function:...", and so on
        continue;
      }
      const auto dot = key.find('.');
      if (dot == std::string::npos) continue;
      schemas.push_back(key.substr(0, dot));
      tables.push_back(key.substr(dot + 1));
    }
  }
}

// What a rehearsal runs for a plan: every APPLY step's statements, whether each
// can run inside a transaction at all, and the COPY payload for a copy_rows step.
struct RehearsalInputs {
  std::vector<std::pair<int, std::vector<std::string>>> steps;
  std::vector<bool> forbidden;
  std::vector<json> copy_payloads;
  // A step whose statements change the schema through a SELECT, and so must be
  // EXECUTED to be rehearsed. See Catalog::verify_statement.
  std::vector<bool> execute;
  // Checks a step asks to have made in ANOTHER database of the same server
  // (detail.rehearse_elsewhere): {step, database, sql[]}. A pg_cron job
  // scheduled from the maintenance database runs somewhere else, and whether
  // its command can work is only answerable there.
  std::vector<json> elsewhere;
  // Parallel to `steps`: for a step the rehearsal does not run, the statements
  // that check its definition on an empty copy of its table
  // (detail.rehearse_on_copy), or null.
  std::vector<json> on_copy;
  // Steps rehearsed as nothing, on purpose, that leave no gap behind them: a
  // VALIDATE CONSTRAINT. Reported as unverified by note_not_run.
  std::vector<int> not_run;
  // Parallel to `steps`: a step run for its rows, without the rehearsal's
  // statement timeout. See rehearsal_inputs.
  std::vector<bool> untimed;
  // Row-level steps whose statements are PLANNED and not executed, and the
  // ones a chain executes. Reported apart: a statement that plans says nothing
  // of the rows it will meet.
  std::vector<int> planned_only;
  std::vector<int> rows_executed;
};

// The kinds that write rows through a statement a rehearsal can only plan.
// copy_rows is not among them: its rows are streamed for real.
inline bool is_row_kind(const std::string& kind) {
  return kind == "insert_rows" || kind == "update_rows" || kind == "delete_rows" ||
         kind == "merge_rows" || kind == "backfill";
}

// A row-level step that was only planned is not a step that was checked.
// Reported from the field: a chain said "rehearsed" for an insert whose select
// cast '' to a date, and the apply failed on that row at once.
inline void note_planned_only(const RehearsalInputs& inputs, Catalog::DryRun& dry) {
  for (const int ordinal : inputs.planned_only) {
    if (std::find(dry.unverified_steps.begin(), dry.unverified_steps.end(), ordinal) ==
        dry.unverified_steps.end()) {
      dry.unverified_steps.push_back(ordinal);
    }
  }
  std::sort(dry.unverified_steps.begin(), dry.unverified_steps.end());
}

// Adds the steps that were deliberately not run to what the dry run reports as
// unverified. They did not go through the loop as skipped steps, because a
// skip there makes every later failure a gap, and these leave none.
inline void note_not_run(const RehearsalInputs& inputs, Catalog::DryRun& dry) {
  for (const int ordinal : inputs.not_run) {
    if (std::find(dry.unverified_steps.begin(), dry.unverified_steps.end(), ordinal) ==
        dry.unverified_steps.end()) {
      dry.unverified_steps.push_back(ordinal);
    }
  }
  std::sort(dry.unverified_steps.begin(), dry.unverified_steps.end());
}

// Why each unverified step was not checked, by ordinal: a reader deciding
// whether to trust a plan is owed the reason, not a list of numbers.
inline json unverified_reasons(const Plan& plan, const std::vector<int>& unverified,
                               const std::vector<int>& definition_checked = {},
                               const std::vector<int>& planned_only = {}) {
  json why = json::object();
  for (const auto& step : plan.steps) {
    if (std::find(unverified.begin(), unverified.end(), step.ordinal) == unverified.end()) {
      continue;
    }
    std::string reason;
    if (step.detail.contains("not_rehearsed")) {
      reason = step.detail.value("not_rehearsed", "");
    } else if (step.txn_class == TxnClass::kForbidden) {
      reason = "it cannot run inside a transaction block";
    } else if (std::find(planned_only.begin(), planned_only.end(), step.ordinal) !=
               planned_only.end()) {
      reason = "its statement was planned, not executed: a row it reads or writes can "
               "still fail it";
      if (step.txn_class == TxnClass::kOwnTxnPerBatch) {
        reason += ". A paced walk commits batch by batch, which a rehearsal cannot "
                  "take back";
      } else {
        reason += ". --dry-run=chain executes it, on an empty database or a restored "
                  "copy";
      }
    } else {
      reason = "it was not reached, or could only be checked weakly; see the note";
    }
    if (std::find(definition_checked.begin(), definition_checked.end(), step.ordinal) !=
        definition_checked.end()) {
      reason += ". Its definition was accepted on an empty copy of the table, which "
                "tries neither the rows nor the time the build takes";
    }
    why[std::to_string(step.ordinal)] = reason;
  }
  return why;
}
// One step's check in another database: connect there as the same role, run
// the statements in a transaction, roll it back. A statement the server
// refuses is a problem of that step; so is not being able to get there, said
// as what it is rather than left to look like a clean check.
inline void rehearse_elsewhere(const ConnConfig& cfg, const json& e, Catalog::DryRun& dry) {
  const auto database = e.value("database", "");
  const int step = e.value("step", -1);
  ConnConfig there = cfg;
  there.conninfo = with_dbname(cfg.conninfo, database);
  there.dbname = database;
  std::string current;
  try {
    WriteSession session(there);
    session.begin("pg_laswell/dry-run elsewhere (rolled back)");
    for (const auto& q : e.value("sql", json::array())) {
      current = q.get<std::string>();
      session.txn().exec(current);
    }
    session.rollback();
  } catch (const pqxx::sql_error& err) {
    dry.problems.push_back(Catalog::Problem{step, std::string(err.sqlstate()),
                                            Catalog::server_message(err.what()),
                                            "in database " + database + ": " + current});
  } catch (const std::exception& err) {
    dry.problems.push_back(Catalog::Problem{
        step, "", std::string("could not check in database ") + database + ": " + err.what(),
        current});
  }
}

// `run_scans` is for the chain rehearsal only: it is for an empty database or
// a restored copy, holds every lock until its final rollback anyway, and is
// asked precisely to find what an apply would -- a violating row included.
inline RehearsalInputs rehearsal_inputs(const Plan& plan, bool run_scans = false) {
  RehearsalInputs r;
  for (const auto& step : plan.steps) {
    if (step.action != Action::kApply) continue;
    // A step the planner says must not run here (planner.h, do_not_rehearse):
    // the scan of a split recipe, which this one transaction would run under
    // the lock the recipe exists to release first. Where skipping it leaves a
    // gap later steps may trip on, it is treated exactly as a step that cannot
    // run in a transaction is. Where it leaves none, it is rehearsed as
    // nothing at all, and listed as not rehearsed.
    if ((!run_scans || step.detail.value("never_rehearsed", false)) &&
        step.detail.contains("not_rehearsed")) {
      const bool gap = step.detail.value("not_rehearsed_leaves_gap", false);
      r.steps.emplace_back(step.ordinal, std::vector<std::string>{});
      r.forbidden.push_back(gap);
      r.copy_payloads.push_back(json());
      r.execute.push_back(false);
      r.untimed.push_back(false);
      r.on_copy.push_back(gap ? step.detail.value("rehearse_on_copy", json()) : json());
      if (!gap) r.not_run.push_back(step.ordinal);
      continue;
    }
    // Rehearsed with the maintenance_work_mem it will run with, exactly as the
    // executor sets it on a transactional step -- a dry run that runs a step
    // with other settings than the real one is not rehearsing it.
    const int mwm = step.detail.value("maintenance_work_mem_mb", 0);
    if (mwm > 0 && step.txn_class != TxnClass::kForbidden &&
        !step.detail.contains("copy_rows")) {
      std::vector<std::string> sql = {"SET LOCAL maintenance_work_mem = '" +
                                      std::to_string(mwm) + "MB';"};
      sql.insert(sql.end(), step.sql.begin(), step.sql.end());
      sql.push_back("SET LOCAL maintenance_work_mem TO DEFAULT;");
      r.steps.emplace_back(step.ordinal, sql);
    } else {
      r.steps.emplace_back(step.ordinal, step.sql);
    }
    // Statements a step wants run in the REHEARSAL only, after its own, inside
    // the same rolled-back transaction: a check that must see what the step
    // and the ones before it made, and that has no business in the real run or
    // in the ledger's record of it. Only for a step that is rehearsed at all.
    if (step.txn_class != TxnClass::kForbidden && step.detail.contains("rehearse_only")) {
      for (const auto& q : step.detail["rehearse_only"]) {
        r.steps.back().second.push_back(q.get<std::string>());
      }
    }
    if (step.detail.contains("rehearse_elsewhere")) {
      json e = step.detail["rehearse_elsewhere"];
      e["step"] = step.ordinal;
      r.elsewhere.push_back(std::move(e));
    }
    r.forbidden.push_back(step.txn_class == TxnClass::kForbidden);
    r.on_copy.push_back(step.txn_class == TxnClass::kForbidden
                            ? step.detail.value("rehearse_on_copy", json())
                            : json());
    r.copy_payloads.push_back(step.detail.contains("copy_rows") ? step.detail : json());
    // A row-level step. Its statement is planned and never executed, so what a
    // row would do to it -- a cast that fails, a key that collides -- is not
    // found; it is listed as planned, not as checked. The chain executes the
    // ones that are one statement in the group's transaction: it is for an
    // empty database or a restored copy, and everything it does is rolled
    // back. A paced walk is not run even there: it commits batch by batch.
    //
    // A walk is a row-level step whatever intent it came from: the fill an
    // add_column or a set_not_null plans is one, under that intent's kind.
    const bool walk = step.txn_class == TxnClass::kOwnTxnPerBatch;
    const bool row_step = (is_row_kind(step.kind) || walk) &&
                          !step.detail.contains("copy_rows") &&
                          step.txn_class != TxnClass::kForbidden;
    const bool one_statement = row_step && step.txn_class == TxnClass::kRequired &&
                               !step.detail.value("paced", true);
    // The one statement a "paced": false fill puts ahead of its walk
    // (planner_dml.h, single_sql): the same statement the job runs first, so
    // the chain runs it and leaves the walk's own statements, which only do
    // the work when that one is cancelled.
    const bool fill_statement = walk && step.detail.value("single_statement", false) &&
                                !step.sql.empty();
    const bool run_rows = run_scans && (one_statement || fill_statement);
    if (run_scans && fill_statement) {
      r.steps.back().second = std::vector<std::string>{step.sql.front()};
    }
    r.execute.push_back(step.detail.value("rehearse_by", "") == "execution" || run_rows);
    r.untimed.push_back(run_rows);
    if (run_rows) r.rows_executed.push_back(step.ordinal);
    else if (row_step) r.planned_only.push_back(step.ordinal);
  }
  return r;
}

}  // namespace detail

inline json plan_migration_tool(ToolContext& ctx, const json& args) {
  if (!args.contains("spec") || !args["spec"].is_object()) {
    return json{{"error", "planMigration needs a \"spec\" object"},
                {"hint", "Pass the specification document as the spec argument."}};
  }

  Spec spec;
  try {
    spec = parse_spec(args["spec"]);
  } catch (const SpecError& e) {
    return detail::spec_error_payload(e);
  }

  const auto& cfg = ctx.connection(args);
  const bool skip_trust = args.value("skipTrustChecks", false);
  if (!skip_trust) {
    auto refused = detail::trust_gates(ctx, spec, cfg);
    if (!refused.is_null()) return refused;
  }

  // What to observe: see detail::observation_targets.
  std::vector<std::string> schemas, tables, object_keys;
  detail::observation_targets(spec, schemas, tables, object_keys);
  Catalog cat(cfg, ctx.cache);
  const auto obs = cat.observe(schemas, tables, object_keys);
  auto plan = plan_migration(spec, obs, cfg.executor);

  // An earlier form of this specification that was started and did not finish.
  // Said, and nothing more: the plan is the same either way. A note and not a
  // warning, so it is outside planDigest -- what the ledger holds is not part
  // of what this plan will do.
  json earlier_forms = json::array();
  try {
    Ledger forms(cfg, ctx.cache);
    const auto earlier = forms.unfinished_earlier_forms(spec.id, spec.digest);
    earlier_forms = earlier;
    if (!earlier.empty()) {
      for (const auto& f : earlier) {
        plan.advisories.push_back(
            "an earlier form of this specification (" +
            f.value("specDigest", "").substr(0, 12) + "…) was started by job " +
            f.value("jobId", "") + " at " + f.value("startedAt", "") +
            " and did not finish (" + f.value("state", "") + "); its walks wrote " +
            std::to_string(f.value("rowsWritten", 0LL)) +
            " rows. Its cursor is not used: the specification has changed, so "
            "this plan starts from the first row, and what the earlier job "
            "committed is still in the table.");
      }
    }
  } catch (const std::exception&) {
    // No ledger yet, or one this role cannot read: nothing to say.
  }

  // The language the server answers this role in, where it is not English: the
  // session asked for English and was refused (session.h, english_messages).
  // An advisory, so outside planDigest -- it changes nothing the plan will do.
  try {
    ReadSession s(cfg, std::nullopt, ctx.cache);
    const auto r = s.txn().exec("SELECT current_setting('lc_messages'), current_user");
    const auto language = r[0][0].as<std::string>();
    if (!detail::is_english_messages(language)) {
      plan.advisories.push_back(
          "the server's messages reach this role in " + language +
          ", not in English: lc_messages is a superuser's setting and " +
          r[0][1].as<std::string>() +
          " may not set it for its own session. The errors the ledger records "
          "will be in that language, and a hint this tool gives from a "
          "message's wording is given as a guess. A superuser allows it with "
          "GRANT SET ON PARAMETER lc_messages TO " +
          detail::quote_identifier(r[0][1].as<std::string>()) +
          "; it changes the language of this role's messages and nothing else.");
    }
  } catch (const std::exception&) {
    // A reading that fails says nothing; the plan does not depend on it.
  }

  json out = plan.to_json();
  if (!earlier_forms.empty()) out["earlierForms"] = earlier_forms;

  // Apply the plan in a transaction that never commits, so the later steps are
  // checked against the schema the earlier ones produce. This is the property
  // the whole project rests on: PostgreSQL DDL is transactional, so a plan can
  // be tried before it is trusted.
  if (plan.ok && args.value("dryRun", true)) {
    const auto inputs = detail::rehearsal_inputs(plan);
    // Timed, because it takes real locks on the live schema BEFORE any job
    // exists: laswell.job.started_at is after it. The plan a job stores is
    // this document, so the time spent here is kept with the job.
    const auto rehearsal_began = std::chrono::steady_clock::now();
    auto dry = cat.dry_run(inputs.steps, inputs.forbidden, obs.server_version,
                           inputs.copy_payloads, inputs.execute, inputs.on_copy);
    const auto rehearsal_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - rehearsal_began).count();
    detail::note_not_run(inputs, dry);
    if (dry.ran) detail::note_planned_only(inputs, dry);
    // Checks in another database of the same server, each in its own
    // transaction there, rolled back. That database is read as it is NOW: this
    // dry run's own changes are in a transaction it cannot see.
    if (dry.ran) {
      for (const auto& e : inputs.elsewhere) {
        detail::rehearse_elsewhere(cfg, e, dry);
      }
    }
    json d{{"ran", dry.ran},
           {"durationMs", rehearsal_ms},
           {"unverifiedSteps", dry.unverified_steps},
           {"unverifiedWhy", detail::unverified_reasons(plan, dry.unverified_steps,
                                                        dry.definition_checked,
                                                        inputs.planned_only)},
           {"plannedNotExecuted", inputs.planned_only},
           {"note",
            "the plan was applied in a transaction and rolled back; nothing "
            "was committed. It took the locks its steps take, on the live "
            "schema, for durationMs at most. Steps listed as unverified were "
            "not run -- one that cannot run inside a transaction block (CREATE "
            "INDEX CONCURRENTLY), or the scan of a split recipe (VALIDATE "
            "CONSTRAINT), which in this one transaction would run under the "
            "lock the recipe exists to release first, or a statement that "
            "reads or rewrites a whole table under a lock that blocks writes, "
            "or a statement that writes rows, which was planned and not "
            "executed (plannedNotExecuted) -- and unverifiedWhy says which. "
            "They were skipped rather than silently passed."}};
    if (!dry.skipped_reason.empty()) d["skippedReason"] = dry.skipped_reason;
    // Named separately from the note, which a later branch may overwrite: a
    // reader deciding whether to trust this plan needs to see that some of it
    // was checked more weakly than the rest.
    if (!dry.weak_verification.empty()) {
      d["weakVerification"] = dry.weak_verification;
    }
    if (dry.depends_on_skipped) {
      d["note"] =
          "verification stopped at a step that failed after one which cannot run "
          "inside a transaction block was skipped -- a concurrent index build, "
          "which a dry run cannot make. The step may need what that one would "
          "have made, so it and those after it are unverified rather than wrong.";
    }
    if (dry.timed_out_at >= 0) {
      d["timedOutAtStep"] = dry.timed_out_at;
      d["note"] =
          "the dry run stopped at a step that does real work -- a scan, most "
          "likely -- rather than holding the earlier steps' locks for the "
          "length of it. A planning call must never block writes. Everything "
          "from that step on is unverified; raise "
          "dry_run_statement_timeout_ms if you want it checked, knowing what "
          "that costs.";
    }
    if (dry.lock_unavailable_at >= 0) {
      d["lockUnavailableAtStep"] = dry.lock_unavailable_at;
      d["note"] =
          "the dry run stopped at a step whose exclusive lock was not available: "
          "something else holds the table. It waited a fraction of a second and "
          "no longer, because the application queues behind such a request and a "
          "planning call must not make it wait. Everything from that step on is "
          "unverified. The job asks again and again for the same lock, each time "
          "as briefly; pg_licht currentLocks names the holder.";
    }
    if (!dry.problems.empty()) {
      // `problems` stays an array of strings, because callers read it as one.
      // The SQLSTATE now leads each line, since that is the part a reader can
      // look up, and `problemDetail` carries the same facts apart so a formatter
      // can lay them out instead of re-parsing a sentence.
      json problems = json::array();
      json detail = json::array();
      for (const auto& prob : dry.problems) {
        problems.push_back("step " + std::to_string(prob.step) + ": " +
                           (prob.sqlstate.empty() ? "" : prob.sqlstate + " ") +
                           prob.message);
        detail.push_back(json{{"step", prob.step},
                              {"sqlstate", prob.sqlstate},
                              {"message", prob.message},
                              {"statement", prob.statement}});
      }
      d["problems"] = problems;
      d["problemDetail"] = detail;
      out["ok"] = false;
      out["error"] = "the plan failed when applied to a rolled-back transaction";
      // A server error carrying a SQLSTATE is the SPECIFICATION's fault far
      // more often than the planner's: the plan was valid SQL and PostgreSQL
      // declined it. The old wording asserted the opposite by default and told
      // the reader to file a defect, which is how "extension citus must be
      // installed in schema pg_catalog" -- a one-key fix in the spec -- became a
      // bug report. Name the likely cause, and keep the defect route for the
      // case that has no server error to explain it.
      std::string hint =
          dry.problems.front().sqlstate.empty()
              ? "Nothing ran against the real schema. If the spec looks right, "
                "this is a pg_laswell defect -- please report it with the "
                "rendered plan."
              : "Nothing ran against the real schema. PostgreSQL rejected a "
                "statement the plan built, so the specification is the first "
                "place to look; report it as a pg_laswell defect if the "
                "statement above is not what the spec asked for.";
      for (const auto& prob : dry.problems) {
        if (prob.message.find("FROM-clause") != std::string::npos ||
            prob.message.find("FROM") != std::string::npos) {
          hint =
              "A backfill's where/set/from expressions reference the target "
              "table BY ITS OWN NAME (\"orders.warehouse_id\"), not by an "
              "alias (\"t.warehouse_id\"). Tables introduced by \"from\" "
              "are referenced by the alias \"from\" gives them.";
          break;
        }
      }
      out["hint"] = hint;
    }
    out["dryRun"] = d;
  }

  out["planDigest"] = plan.digest();
  out["rendered"] = plan.render();
  out["executed"] = false;
  if (skip_trust) {
    out["draft"] = true;
    out["note"] =
        "planned with skipTrustChecks: signatures were not verified, and this "
        "plan cannot be executed.";
  }
  return out;
}

// --- startMigration --------------------------------------------------------
//
// Returns immediately with a job id. The work outlives the call, because the
// stdio loop must stay answerable while a migration runs -- that is the whole
// reason the job registry exists.
// A CHAINED REHEARSAL: every pending specification, in dependency order, each
// planned against the schema the ones before it produced -- in transactions that
// are all rolled back at the end.
//
// Why it exists. A plain dry run plans each specification against the database
// as it is NOW, so in a repository nobody has applied yet, the second
// specification is refused for a table the first one only would have created.
// That is the dry run telling the truth about what it can see, and it made the
// commonest question about a new or regenerated repository -- "does this build
// the schema it claims?" -- unanswerable without applying it for real.
//
// How. One transaction per connection, a SAVEPOINT per specification. Each
// specification is OBSERVED THROUGH THAT TRANSACTION, so the reading includes the
// uncommitted DDL of everything before it, then planned and rehearsed step by
// step. A specification that fails is rolled back to its savepoint and reported;
// the chain goes on, so one pass reports every independent problem rather than
// the first.
//
// What it costs, and why it is a separate mode. Every lock every specification
// takes is held until the final rollback -- a repository's worth of
// AccessExclusiveLocks. Against production that blocks the application for the
// whole run, the precise opposite of what this tool is for. So --dry-run keeps
// its meaning (per specification, safe anywhere, shallow), and this is
// --dry-run=chain, for an empty database or a restored copy.
//
// What it cannot check: a step that cannot run in a transaction at all --
// CREATE INDEX CONCURRENTLY, a subscription -- is skipped and listed as
// unverified, and a later failure that may depend on what it would have made is
// reported as a gap in the rehearsal rather than a defect.
class ChainRehearsal {
 public:
  explicit ChainRehearsal(ToolContext& ctx) : ctx_(ctx) {}
  ~ChainRehearsal() { end(); }
  ChainRehearsal(const ChainRehearsal&) = delete;
  ChainRehearsal& operator=(const ChainRehearsal&) = delete;

  // Rehearse ONE specification on top of every specification rehearsed before it
  // on the same connection. Returns the plan, with `rehearsal` saying what ran,
  // or an error payload in the shape planMigration uses.
  json rehearse(const json& doc, const std::string& connection) {
    Spec spec;
    try {
      spec = parse_spec(doc);
    } catch (const SpecError& e) {
      return detail::spec_error_payload(e);
    }
    json args{{"spec", doc}};
    if (!connection.empty()) args["connection"] = connection;
    const auto& cfg = ctx_.connection(args);
    auto refused = detail::trust_gates(ctx_, spec, cfg);
    if (!refused.is_null()) return refused;

    auto& link = link_for(cfg);
    auto& txn = link.session->txn();
    txn.exec("SAVEPOINT laswell_chain_spec");
    const auto undo = [&txn] {
      txn.exec("ROLLBACK TO SAVEPOINT laswell_chain_spec");
      txn.exec("RELEASE SAVEPOINT laswell_chain_spec");
    };
    try {
      std::vector<std::string> schemas, tables, object_keys;
      detail::observation_targets(spec, schemas, tables, object_keys);
      Catalog cat(cfg, ctx_.cache);
      const auto obs =
          cat.observe_in(txn, link.server_version, schemas, tables, object_keys);
      const auto plan = plan_migration(spec, obs, cfg.executor);
      json out = plan.to_json();
      if (!plan.ok) {
        undo();
        return out;
      }
      const auto inputs = detail::rehearsal_inputs(plan, /*run_scans=*/true);
      Catalog::DryRun dry;
      dry.ran = true;
      const auto result = Catalog::rehearse_steps(
          txn, inputs.steps, inputs.forbidden, link.server_version,
          inputs.copy_payloads, dry, link.skipped_any, inputs.execute, inputs.on_copy,
          inputs.untimed);
      // A row statement the chain did not execute -- a paced walk -- was
      // planned and no more: listed, so that "rehearsed" is not read as
      // covering its rows.
      if (result == Catalog::Rehearsal::kOk) {
        detail::note_planned_only(inputs, dry);
        // Steps no rehearsal can run (planner_base.h, never_rehearse).
        detail::note_not_run(inputs, dry);
      }
      // What this specification skipped stays skipped for the ones after it on
      // the same connection, and a failure there is reported with it.
      const auto skipped_before = link.skipped;
      for (const int ordinal : dry.skipped_steps) {
        link.skipped.push_back(json{{"spec", spec.id}, {"step", ordinal}});
      }
      // A check in ANOTHER database is not made in a chain: what it would look
      // for there may be something an earlier specification of this very chain
      // creates, inside a transaction of its own that is not committed. Listed
      // as unverified rather than failed on a database it cannot see.
      for (const auto& e : inputs.elsewhere) {
        const int ordinal = e.value("step", -1);
        if (std::find(dry.unverified_steps.begin(), dry.unverified_steps.end(), ordinal) ==
            dry.unverified_steps.end()) {
          dry.unverified_steps.push_back(ordinal);
        }
      }

      json r{{"unverifiedSteps", dry.unverified_steps},
             {"unverifiedWhy", detail::unverified_reasons(plan, dry.unverified_steps,
                                                          dry.definition_checked,
                                                          inputs.planned_only)},
             {"plannedNotExecuted", inputs.planned_only},
             {"rowStatementsExecuted", inputs.rows_executed}};
      if (!dry.weak_verification.empty()) r["weakVerification"] = dry.weak_verification;
      if (result == Catalog::Rehearsal::kOk) {
        // KEPT: the next specification plans against what this one made.
        txn.exec("RELEASE SAVEPOINT laswell_chain_spec");
        r["outcome"] = "rehearsed";
      } else {
        // A failed statement aborts the transaction, so every non-clean ending
        // rolls back to the savepoint -- and this specification's effects are
        // then absent for anything after it, which the caller reports.
        undo();
        if (result == Catalog::Rehearsal::kFailed) {
          r["outcome"] = "failed";
          json problems = json::array();
          for (const auto& prob : dry.problems) {
            problems.push_back(json{{"step", prob.step},
                                    {"sqlstate", prob.sqlstate},
                                    {"message", prob.message},
                                    {"statement", prob.statement}});
          }
          r["problemDetail"] = problems;
          out["ok"] = false;
          out["error"] =
              "the plan failed when applied on top of the specifications "
              "rehearsed before it";
        } else {
          r["outcome"] = "incomplete";
          r["reason"] =
              result == Catalog::Rehearsal::kTimedOut
                  ? "a step does real work the rehearsal declined to finish "
                    "(dry_run_statement_timeout_ms)"
                  : "a step failed after one that cannot run in a transaction "
                    "was skipped, so it may depend on what that step would have "
                    "made";
          // Which step, what it ran, what the server said, and what had been
          // skipped by then -- in this specification and in the ones before it.
          if (result == Catalog::Rehearsal::kGap) {
            r["failedStep"] = json{{"step", dry.gap.step},
                                   {"sqlstate", dry.gap.sqlstate},
                                   {"message", dry.gap.message},
                                   {"statement", dry.gap.statement}};
            json skipped = skipped_before;
            for (const int ordinal : dry.skipped_steps) {
              skipped.push_back(json{{"spec", spec.id}, {"step", ordinal}});
            }
            r["skippedBefore"] = skipped;
          } else {
            if (dry.timed_out_at >= 0) r["timedOutAtStep"] = dry.timed_out_at;
            if (dry.lock_unavailable_at >= 0) {
              r["lockUnavailableAtStep"] = dry.lock_unavailable_at;
              r["reason"] = "a step's exclusive lock was not available within the "
                            "short wait a rehearsal allows itself";
            }
          }
        }
      }
      out["rehearsal"] = r;
      return out;
    } catch (const std::exception& e) {
      undo();
      return json{{"error", std::string("the rehearsal could not plan this "
                                        "specification: ") + e.what()},
                  {"hint", "Nothing is committed: the whole rehearsal is rolled "
                           "back at the end."}};
    }
  }

  // Rolls back every connection's transaction. Nothing a rehearsal does is ever
  // committed -- including when it ends by an exception.
  void end() {
    for (auto& [name, link] : links_) {
      if (link.session) {
        try {
          link.session->rollback();
        } catch (...) {
        }
        link.session.reset();
      }
    }
    links_.clear();
  }

 private:
  struct Link {
    std::unique_ptr<WriteSession> session;
    int server_version = 0;
    bool skipped_any = false;  // across every specification on this connection
    json skipped = json::array();  // which: {spec, step}, in the order skipped
  };

  Link& link_for(const ConnConfig& cfg) {
    auto it = links_.find(cfg.name);
    if (it != links_.end()) return it->second;
    ConnConfig c = Catalog(cfg, ctx_.cache).rehearsal_config();
    // The self-guard is idle_in_transaction_session_timeout = commit_interval_ms
    // * 3, three seconds by default. A rehearsal is not paced; its idle gaps are
    // the deployment reading the next file and verifying its signature on
    // another connection, and a guard firing in one of them would abort every
    // specification rehearsed so far. A minute still tears down a hung process.
    c.executor.commit_interval_ms = std::max(c.executor.commit_interval_ms, 20000);
    Link link;
    link.session = std::make_unique<WriteSession>(c);
    link.session->begin("pg_laswell/dry-run chain (rolled back)");
    link.server_version = link.session->server_version();
    return links_.emplace(cfg.name, std::move(link)).first->second;
  }

  ToolContext& ctx_;
  std::map<std::string, Link> links_;
};

inline json start_migration(ToolContext& ctx, const json& args) {
  if (ctx.jobs == nullptr) {
    return json{{"error", "this server has no job registry"},
                {"hint", "startMigration is unavailable in this build."}};
  }
  // The environment and release gates, enforced HERE as well as in the
  // repository listing. The listing is what a deployment reads; this is what
  // stops a spec being applied by a direct call that never consulted it.
  // Advisory locks follow the same principle: derive the answer once, enforce
  // it at the point of action, so a caller cannot route around the analysis.
  try {
    const auto spec_probe = parse_spec(args["spec"]);
    if (!spec_probe.target_database.empty() ||
        !spec_probe.target_environment.empty() || !spec_probe.release.empty()) {
      Ledger ledger(ctx.connection(args), ctx.cache);
      const auto st = ledger.status();
      if (!spec_probe.target_database.empty() && !st.database.empty() &&
          spec_probe.target_database != st.database) {
        return json{
            {"accepted", false},
            {"error", "this database is \"" + st.database +
                          "\" and the spec targets \"" +
                          spec_probe.target_database + "\""},
            {"hint", "current_database() is what this compares against. A name "
                     "proves less than target.environment, which is read from "
                     "a table only the owner of the laswell schema can write."}};
      }
      if (!spec_probe.target_environment.empty() &&
          spec_probe.target_environment != st.environment) {
        return json{
            {"accepted", false},
            {"error", "this database is \"" +
                          (st.environment.empty() ? std::string("not labelled")
                                                  : st.environment) +
                          "\" and the spec targets \"" +
                          spec_probe.target_environment + "\""},
            {"hint", "laswell.environment says which database this is, and only "
                     "the owner of that schema can change it."}};
      }
      if (!spec_probe.release.empty() &&
          st.releases_ready.count(spec_probe.release) == 0) {
        return json{
            {"accepted", false},
            {"error", "release \"" + spec_probe.release +
                          "\" is not marked ready in this database"},
            {"hint", "Approve it in laswell.release, as the owner of the "
                     "laswell schema. Until then every spec carrying this tag "
                     "is held."}};
      }
    }
  } catch (const SpecError&) {
    // A spec that does not parse is plan_migration_tool's error to report, in
    // its own words, rather than a worse one from here.
  }

  const auto planned = plan_migration_tool(ctx, args);
  if (planned.contains("error")) return planned;
  if (!planned.value("ok", false)) {
    json out = planned;
    out["accepted"] = false;
    out["hint"] = "The plan was refused; nothing was started.";
    return out;
  }
  if (planned.value("draft", false)) {
    return json{{"error", "a draft plan cannot be executed"},
                {"hint",
                 "This plan was produced with skipTrustChecks, so its "
                 "signatures were never verified. Sign the spec and plan again."}};
  }

  const auto& cfg = ctx.connection(args);
  // Before anything is started: set the ledger right about jobs whose process
  // died. Nothing else ever does -- a job's row is closed by the process that
  // runs it -- and a ledger that says a change is in progress which is not is
  // wrong about the one thing it is for. Never allowed to stop the run.
  json reconciled = json::array();
  try {
    Ledger reconciler(cfg, nullptr);
    reconciled = reconciler.reconcile_dead_jobs();
  } catch (const std::exception&) {
  }
  if (ctx.jobs->running_count() >= cfg.executor.max_concurrent_jobs) {
    return json{{"error", "the concurrency limit is reached"},
                {"hint", "max_concurrent_jobs is " +
                             std::to_string(cfg.executor.max_concurrent_jobs) +
                             "; wait for a job to finish or raise it in "
                             "[executor]."},
                {"running", ctx.jobs->running_count()}};
  }

  const auto spec = parse_spec(args["spec"]);
  Ledger status_ledger(cfg, ctx.cache);
  const auto signer = status_ledger.verify_signer(spec);
  if (!signer.verified) {
    return json{{"error", signer.reason}, {"hint", "Call validateSpec."}};
  }

  auto job = ctx.jobs->create(new_job_id());
  job->spec_id = spec.id;
  job->spec_digest = spec.digest;
  job->signer_key_id = signer.key_id;
  job->connection = cfg.name;
  job->plan = planned;
  job->plan_digest = planned.value("planDigest", "");

  // One lock per spec and one per target, so two specs touching the same thing
  // serialise. The targets come from conflict_keys() -- the SAME function the
  // repository groups by -- because a grouping that says two migrations may run
  // together and a lock set that does not agree is worse than either alone.
  std::vector<long long> keys{advisory_key("laswell:spec:" + spec.id)};
  std::set<std::string> targets;
  for (const auto& in : spec.intents) {
    for (const auto& k : conflict_keys(in)) targets.insert(k);
  }
  for (const auto& t : targets) keys.push_back(advisory_key("laswell:target:" + t));
  job->lock_key = keys.front();

  auto ledger = std::make_shared<Ledger>(cfg, nullptr);
  long long migration_id = 0;
  try {
    migration_id = ledger->record_migration(spec, signer.key_id);
  } catch (const std::exception& e) {
    job->state = JobState::kFailed;
    return json{{"error", std::string("could not record the migration: ") + e.what()},
                {"hint",
                 "laswell.migration.signer_key_id references trusted_key, so "
                 "an untrusted signer cannot open a job. Call validateSpec."}};
  }

  std::string conflict;
  if (!ledger->open_job(job->job_id, migration_id, planned,
                        job->plan_digest, planned.value("budget", json::object()),
                        0, keys, &conflict)) {
    job->state = JobState::kFailed;
    return json{{"error", conflict},
                {"hint", "Call jobStatus to see the job that holds it."}};
  }

  // The observer for THIS job's database, not for whichever one happened to be
  // default. Started here rather than at construction so a configuration with
  // ten connections opens observer connections only to the ones it uses.
  if (ctx.observers) ctx.observers->start_for(cfg);
  // The ceiling is process-wide, so it lives on the registry rather than on a
  // job. Re-declared on every start because a caller may name a different
  // connection, and the last word wins -- raising it wakes whoever is waiting.
  ctx.jobs->operations().configure(cfg.executor.max_concurrent_operations);
  OperationGate* gate = &ctx.jobs->operations();
  job->worker = std::thread([cfg, job, ledger, gate] {
    Executor(cfg, job, ledger.get(), gate).run();
  });

  json started{{"jobId", job->job_id},
               {"accepted", true},
               {"specId", spec.id},
               {"specDigest", spec.digest},
               {"planDigest", job->plan_digest},
               {"signerKeyId", signer.key_id},
               {"note",
                "the work runs in the background; poll jobStatus for progress, "
                "contention and an ETA. The planDigest above is the plan that "
                "is being executed -- it must equal what planMigration showed."}};
  if (!reconciled.empty()) started["interruptedJobsMarked"] = reconciled;
  if (planned.contains("earlierForms")) started["earlierForms"] = planned["earlierForms"];
  return started;
}

// --- jobStatus -------------------------------------------------------------
inline json job_snapshot(const Job& j, const ExecutorConfig& e) {
  json out{{"jobId", j.job_id},
           {"specId", j.spec_id},
           {"specDigest", j.spec_digest},
           {"signerKeyId", j.signer_key_id},
           {"planDigest", j.plan_digest},
           {"state", to_string(j.state.load())}};

  const auto now = std::chrono::steady_clock::now();
  const auto end = j.has_finished ? j.finished : now;
  out["elapsedS"] =
      std::chrono::duration<double>(end - j.started).count();

  out["contention"] = json{
      {"directWaiters", j.pacing.direct_waiters.load()},
      {"transitiveWaiters", j.pacing.transitive_waiters.load()},
      {"blockingWaiterPid", j.pacing.blocking_waiter_pid.load()},
      {"oldestWaitMs", j.pacing.oldest_wait_ms.load()},
      {"inflictedBlockedMs", j.pacing.inflicted_blocked_ms.load()},
      {"throttled", j.pacing.throttled.load()},
      {"paused", j.pacing.paused.load()},
      {"thresholds", {{"throttleWaiters", e.throttle_waiters},
                      {"pauseWaiters", e.pause_waiters},
                      {"resumeWaiters", e.resume_waiters}}},
      {"note",
       "counts are TRANSITIVE: a direct-blocker count understates a pile-up, "
       "because pg_blocking_pids() returns direct blockers only. This measures "
       "harm this job causes, and is blind to harm it causes without holding a "
       "lock -- I/O, WAL volume, replication lag. Read those through pg_licht."}};

  if (j.pacing.cic_lockers_total.load() > 0) {
    out["createIndex"] = json{
        {"lockersTotal", j.pacing.cic_lockers_total.load()},
        {"lockersDone", j.pacing.cic_lockers_done.load()},
        {"currentLockerPid", j.pacing.cic_current_locker_pid.load()},
        {"note",
         "a concurrent build waits for transactions that could see the table. "
         "One idle-in-transaction backend stalls it indefinitely while holding "
         "only ShareUpdateExclusiveLock, so nothing looks blocked."}};
  }

  out["workerPid"] = j.pacing.worker_pid.load();
  out["steps"] = j.steps;
  // The step that is running, and for how long. A walk and the one statement
  // say more under "backfill"; for any other step this is all there is, since
  // PostgreSQL reports no progress for a validation or a constraint's build.
  if (j.running_step.is_object() && !is_terminal(j.state.load())) {
    out["runningStep"] = json{
        {"ordinal", j.running_step.value("ordinal", 0)},
        {"kind", j.running_step.value("kind", "")},
        {"elapsedSeconds",
         (detail::steady_ms() - j.running_step.value("startedMs", 0LL)) / 1000}};
    // An unpaced insert_rows: by how much its table's heap has grown since the
    // statement began, as the one statement of a fill says below. Where the
    // observer cannot see the table, that is said and no figure is given.
    {
      const auto was = j.pacing.step_bytes_start.load();
      const auto is = j.pacing.step_bytes_now.load();
      if (is == PacingState::kStepTableUnreadable) {
        out["runningStep"]["tableGrowth"] =
            "not readable: this job's open transaction holds AccessExclusiveLock on "
            "the table, having created or altered it, so no other session can read "
            "its size";
      } else if (j.pacing.step_relation.load() != 0 && was >= 0 && is >= 0) {
        out["runningStep"]["tableBytesGrown"] = std::to_string(std::max(0LL, is - was));
      }
    }
  }
  if (!j.backfill.empty()) out["backfill"] = j.backfill;
  // The one statement of a "paced": false fill, while it runs. PostgreSQL
  // reports no progress for it, so this says how long it has run and how much
  // the table's heap has grown: enough to tell a long statement from a stuck
  // one, and not a share of the work -- new row versions that fit in free
  // space grow nothing.
  if (j.pacing.long_statement.load() && out.contains("backfill") &&
      out["backfill"].value("singleStatement", false)) {
    auto& b = out["backfill"];
    b["elapsedSeconds"] =
        (detail::steady_ms() - j.pacing.long_statement_started_ms.load()) / 1000;
    const auto was = j.pacing.long_statement_bytes_start.load();
    const auto is = j.pacing.long_statement_bytes_now.load();
    if (was >= 0 && is >= 0) b["tableBytesGrown"] = std::to_string(std::max(0LL, is - was));
    b["progressBy"] =
        "none: PostgreSQL reports no progress for one UPDATE; the table's growth "
        "shows that it is writing, not how far it has got";
  }
  if (!j.warnings.empty()) out["warnings"] = j.warnings;
  if (!j.error.is_null()) out["error"] = j.error;
  return out;
}

inline json job_status(ToolContext& ctx, const json& args) {
  if (ctx.jobs == nullptr) {
    return json{{"jobs", json::array()},
                {"error", "this server has no job registry"}};
  }
  const auto& cfg = ctx.connection(args);
  const auto wanted = args.value("jobId", "");

  json jobs = json::array();
  for (const auto& j : ctx.jobs->all()) {
    if (!wanted.empty() && j->job_id != wanted) continue;
    // A SNAPSHOT COPY, taken under the job's own lock and never a reference
    // into live state. This is the invariant that makes the concurrency story
    // auditable in one paragraph.
    std::lock_guard<std::mutex> lock(j->m);
    jobs.push_back(job_snapshot(*j, cfg.executor));
  }

  json out{{"jobs", std::move(jobs)},
           {"concurrency", {{"running", ctx.jobs->running_count()},
                            {"limit", cfg.executor.max_concurrent_jobs}}}};
  try {
    Ledger ledger(cfg, ctx.cache);
    out["interrupted"] = ledger.interrupted_jobs();
  } catch (const std::exception&) {
    // The in-memory answer is still worth returning.
  }
  return out;
}

// --- cancelJob -------------------------------------------------------------
inline json cancel_job(ToolContext& ctx, const json& args) {
  if (ctx.jobs == nullptr) {
    return json{{"error", "this server has no job registry"}};
  }
  const auto id = args.value("jobId", "");
  auto job = ctx.jobs->find(id);
  if (!job) {
    return json{{"error", "no such job: " + id},
                {"hint", "Call jobStatus to list the jobs this server knows."}};
  }
  if (is_terminal(job->state.load())) {
    return json{{"jobId", id},
                {"state", to_string(job->state.load())},
                {"note", "the job had already finished; nothing to cancel"}};
  }
  job->pacing.cancel_stop = true;
  return json{{"jobId", id},
              {"requested", true},
              {"note",
               "cancellation is cooperative: the job stops at its next batch "
               "boundary, after committing what it has done. The cursor is "
               "committed too, so a later job for the same spec digest resumes "
               "from it rather than starting over."}};
}

// --- listMigrations --------------------------------------------------------
inline json list_migrations(ToolContext& ctx, const json& args) {
  // One directory or several. `directories` is the union form: a project per
  // directory, read as one repository, which the ledger permits because it
  // records a spec id and digest and never a file path.
  std::vector<Source> sources;
  if (args.contains("directories")) {
    if (!args["directories"].is_array()) {
      return json{{"error", "\"directories\" must be an array of paths"},
                  {"hint", "Use \"directory\" for one, \"directories\" for several."}};
    }
    for (const auto& d : args["directories"]) {
      if (!d.is_string() || d.get<std::string>().empty()) {
        return json{{"error", "every entry in \"directories\" must be a path"},
                    {"hint", "An empty entry names no folder, so what it was "
                             "meant to contribute cannot be guessed."}};
      }
      sources.push_back(Source{d.get<std::string>(), d.get<std::string>()});
    }
  }
  bool complete = false;
  const auto manifest_path = args.value("manifest", "");
  if (!manifest_path.empty()) {
    Manifest m;
    const auto bad = parse_manifest(manifest_path, m);
    if (!bad.is_null()) return bad;
    for (auto& src : m.sources) sources.push_back(std::move(src));
    complete = m.complete;
  }
  const auto dir = args.value("directory", "");
  if (!dir.empty()) sources.push_back(Source{dir, dir});
  if (sources.empty()) {
    return json{{"error", "listMigrations needs a \"directory\" or \"directories\""},
                {"hint", "Point it at the folder holding the migration specs."}};
  }
  // The caller's connection is the DEFAULT for specifications that name none;
  // each one that names its own is classified against that database instead.
  const auto& cfg = ctx.connection(args);
  MigrationRepository repo(ctx.registry, cfg.name, ctx.cache);
  auto out = repo.scan(sources, args.value("deriveRelations", true), complete);
  if (complete) out["complete"] = true;
  out["connection"] = cfg.name;
  out["database"] = cfg.dbname;
  return out;
}

// --- registration ----------------------------------------------------------

inline json no_args_schema() {
  return json{{"type", "object"},
              {"properties", detail::connection_property()}};
}

inline json spec_schema() {
  json props = detail::spec_property();
  props.update(detail::connection_property());
  return json{{"type", "object"},
              {"properties", props},
              {"required", json::array({"spec"})}};
}

inline json plan_schema_in() {
  json props = detail::spec_property();
  props.update(detail::connection_property());
  props["skipTrustChecks"] = {
      {"type", "boolean"},
      {"description",
       "plan an unsigned draft without verifying signatures. Such a plan can "
       "never be executed."}};
  return json{{"type", "object"},
              {"properties", props},
              {"required", json::array({"spec"})}};
}

// The sole registration site. One entry per tool; tools/list and dispatch are
// both derived from this, so a tool cannot exist without being listed and
// cannot be listed without existing.
inline std::vector<ToolDef> make_tools(ToolContext& ctx) {
  std::vector<ToolDef> tools;

  tools.push_back(ToolDef{
      "checkPrivileges",
      "report what the connecting role can actually do here: whether the "
      "laswell ledger is installed, whether this role can read the trust table "
      "and write the ledger, and whether it can see other backends. Worth "
      "calling first against an unfamiliar connection, because a "
      "privilege-filtered answer is easy to mistake for an empty one.",
      no_args_schema,
      [] { return json{{"type", "object"}}; },
      {true, false, true, false},
      [&ctx](const json& a) { return check_privileges(ctx, a); }});

  tools.push_back(ToolDef{
      "getSpecDigest",
      "return the exact canonical bytes to sign for a specification, and their "
      "SHA-256 digest. Sign these bytes; pg_laswell verifies signatures but "
      "never creates them, so the private key stays outside this process.",
      spec_schema,
      [] { return json{{"type", "object"}}; },
      {true, false, true, false},
      [&ctx](const json& a) { return get_spec_digest(ctx, a); }});

  tools.push_back(ToolDef{
      "validateSpec",
      "parse a specification and check it against both trust gates: this "
      "machine's configured keys, and the keys the target database itself "
      "trusts. Reports the ledger's state too, so 'you have not bootstrapped' "
      "is distinguishable from 'your signer is not trusted here'.",
      spec_schema,
      [] { return json{{"type", "object"}}; },
      {true, false, true, false},
      [&ctx](const json& a) { return validate_spec(ctx, a); }});

  tools.push_back(ToolDef{
      "planMigration",
      "measure the target tables and produce the ordered plan that would be "
      "applied, saying which reading decided each choice. Executes nothing. "
      "The plan names its transaction-group boundaries, which is where "
      "atomicity ends, and carries a planDigest that startMigration must "
      "reproduce.",
      plan_schema_in,
      [] { return json{{"type", "object"}}; },
      {true, false, true, false},
      [&ctx](const json& a) { return plan_migration_tool(ctx, a); }});

  tools.push_back(ToolDef{
      "listMigrations",
      "read a directory of specs and report what is pending against THIS "
      "database, in dependency order, with the groups that may run "
      "concurrently. Also flags any spec that was edited after it was applied "
      "-- the database no longer matches the file that claims to describe it.",
      [] {
        json props{{"directory",
                    {{"type", "string"},
                     {"description", "folder holding the migration specs"}}},
                   {"directories",
                    {{"type", "array"},
                     {"items", {{"type", "string"}}},
                     {"description",
                      "several such folders, read as ONE repository: a project "
                      "per directory, with depends_on crossing between them. "
                      "An id claimed by two directories is refused rather than "
                      "resolved. Use instead of `directory`, or alongside it."}}},
                   {"manifest",
                    {{"type", "string"},
                     {"description",
                      "path to a manifest naming the sources this deployment "
                      "is made of. Its `complete: true` asserts they are ALL "
                      "of it, which puts the drift check back to full "
                      "strength: every migration the ledger records must be "
                      "described by a file here, in any epoch."}}},
                   {"deriveRelations",
                    {{"type", "boolean"},
                     {"description",
                      "derive what each migration touches by planning it and "
                      "reading foreign keys; needed for concurrency advice. "
                      "Default true."}}}};
        props.update(detail::connection_property());
        return json{{"type", "object"},
                    {"properties", props},
                    // Neither alone is required; one of the two is, which a
                    // JSON Schema `required` cannot say. The tool reports the
                    // omission itself.
                    {"required", json::array()}};
      },
      [] { return json{{"type", "object"}}; },
      {true, false, true, false},
      [&ctx](const json& a) { return list_migrations(ctx, a); }});

  tools.push_back(ToolDef{
      "startMigration",
      "plan and then apply a signed specification. Returns a jobId "
      "immediately; the work runs in the background. The plan it executes is "
      "byte-identically what planMigration showed, which the matching "
      "planDigest proves.",
      plan_schema_in,
      [] {
        return json{{"type", "object"},
                    {"properties",
                     {{"jobId", {{"type", "string"}}},
                      {"planDigest", {{"type", "string"}}}}}};
      },
      {false, true, false, true},
      [&ctx](const json& a) { return start_migration(ctx, a); }});

  tools.push_back(ToolDef{
      "jobStatus",
      "report every migration this server is running: per-step progress, the "
      "backfill's commit-reason histogram, and the contention it is causing "
      "measured as backends TRANSITIVELY blocked by it. Also lists jobs that "
      "died with their connection.",
      [] {
        return json{{"type", "object"},
                    {"properties",
                     {{"jobId",
                       {{"type", "string"},
                        {"description", "one job; omit for all of them"}}},
                      {"connection", {{"type", "string"}}}}}};
      },
      [] { return json{{"type", "object"}}; },
      {true, false, true, false},
      [&ctx](const json& a) { return job_status(ctx, a); }});

  tools.push_back(ToolDef{
      "cancelJob",
      "ask a running migration to stop. Cooperative: it stops at the next "
      "batch boundary after committing what it has done, and the committed "
      "cursor lets a later job resume rather than start over.",
      [] {
        return json{{"type", "object"},
                    {"properties", {{"jobId", {{"type", "string"}}}}},
                    {"required", json::array({"jobId"})}};
      },
      [] { return json{{"type", "object"}}; },
      {false, false, true, false},
      [&ctx](const json& a) { return cancel_job(ctx, a); }});

  return tools;
}

}  // namespace pglaswell
