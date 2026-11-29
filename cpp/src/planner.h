#pragma once

// The planner: (Spec, Observations, ExecutorConfig) -> Plan.
//
// THIS HEADER MUST NOT INCLUDE PQXX, and a test asserts it does not. Purity is
// the mechanism that makes "deterministic" testable: with a fixed Observations
// literal, plan_migration() must produce byte-identical JSON with no server in
// the loop. Everything that could vary -- clock, catalog, configuration -- is
// an explicit input.
//
// The planner's job is to answer "how", having been told "what". Its output
// says WHICH MEASUREMENT DECIDED EACH CHOICE, because a plan whose reasoning
// cannot be checked is a recipe, and recipes are what this tool exists to
// replace.

#include "planner_base.h"
#include "planner_dml.h"

namespace pglaswell {

// Inside the namespace, like every module header: what a module's kinds leave
// behind for the steps after them. Included HERE because project() below is the
// first thing that reaches for it, and a module header included down with the
// planners (line ~800) would arrive several hundred lines too late.
#include "modules/enabled_project_headers.h"


// A storage-parameter list as PostgreSQL wants it inside WITH (...) or
// SET (...). Shared, because create_table and set_table_options both write one
// and two renderers for one syntax drift the day the second is written.
//
// The keys arrive from a json object, which nlohmann keeps sorted, so the
// rendering is deterministic and planDigest is stable across runs.
inline std::string storage_parameters(const json& options) {
  std::vector<std::string> pairs;
  for (const auto& [k, v] : options.items()) {
    pairs.push_back(k + " = " + (v.is_string() ? v.get<std::string>() : v.dump()));
  }
  return detail::join(pairs, ", ");
}

// One key column of an index, in the form the spec now allows: a bare name, or
// an object naming a column or an expression with an optional operator class,
// direction and nulls placement.
struct IndexColumn {
  std::string name;        // empty when this is an expression
  std::string expression;  // empty when this is a column
  std::string opclass;     // empty means the type's default
  std::string direction;   // "asc", "desc", or empty for PostgreSQL's default
  std::string nulls;       // "first", "last", or empty for the default
};

inline std::vector<IndexColumn> index_columns(const json& body) {
  std::vector<IndexColumn> out;
  for (const auto& c : body.value("columns", json::array())) {
    IndexColumn k;
    if (c.is_string()) {
      k.name = c.get<std::string>();
    } else {
      k.name = c.value("name", "");
      k.expression = c.value("expression", "");
      k.opclass = c.value("opclass", "");
      k.direction = c.value("direction", "");
      k.nulls = c.value("nulls", "");
    }
    out.push_back(std::move(k));
  }
  return out;
}

// One key column as PostgreSQL's grammar wants it:
//   { name | ( expression ) } [ opclass ] [ ASC | DESC ] [ NULLS FIRST | LAST ]
// The operator class comes BEFORE the direction, which is the one ordering in
// this clause that reads backwards from how people say it.
inline std::string index_column_sql(const IndexColumn& k) {
  std::string out = k.expression.empty()
                        ? detail::quote_identifier(k.name)
                        : "(" + k.expression + ")";
  if (!k.opclass.empty()) out += " " + detail::quote_identifier(k.opclass);
  if (k.direction == "desc") out += " DESC";
  else if (k.direction == "asc") out += " ASC";
  if (k.nulls == "first") out += " NULLS FIRST";
  else if (k.nulls == "last") out += " NULLS LAST";
  return out;
}

// An index's storage parameters, as `name=value` strings in name order -- the
// vocabulary pg_class.reloptions reports, so a planned index and a built one
// compare directly. Booleans are spelled true/false whichever of PostgreSQL's
// spellings was used (on, yes, 1 ...), because the server stores a reloption
// exactly as written: measured, WITH (fastupdate = off) reads back as
// "fastupdate=off", and the same index written with false would otherwise look
// different.
inline std::string normalize_reloption(std::string opt) {
  for (auto& c : opt) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  const auto eq = opt.find('=');
  if (eq == std::string::npos) return opt;
  const auto value = opt.substr(eq + 1);
  if (value == "on" || value == "yes" || value == "true") return opt.substr(0, eq + 1) + "true";
  if (value == "off" || value == "no" || value == "false") return opt.substr(0, eq + 1) + "false";
  return opt;
}

inline std::vector<std::string> index_options(const json& body) {
  std::vector<std::string> out;
  const auto w = body.value("with", json::object());
  for (auto it = w.begin(); it != w.end(); ++it) {
    const auto& v = it.value();
    std::string text = v.is_string() ? v.get<std::string>()
                       : v.is_boolean() ? (v.get<bool>() ? "true" : "false")
                                        : v.dump();
    out.push_back(normalize_reloption(it.key() + "=" + text));
  }
  std::sort(out.begin(), out.end());
  return out;
}

inline std::vector<std::string> catalog_index_options(const json& index) {
  std::vector<std::string> out;
  for (const auto& o : index.value("options", json::array())) {
    out.push_back(normalize_reloption(o.get<std::string>()));
  }
  std::sort(out.begin(), out.end());
  return out;
}

// " WITH (name = value, ...)", or nothing. Words are passed as literals, which
// every reloption accepts; numbers and booleans as themselves.
inline std::string index_with_sql(const json& body) {
  const auto w = body.value("with", json::object());
  if (w.empty()) return "";
  std::vector<std::string> parts;
  for (auto it = w.begin(); it != w.end(); ++it) {
    const auto& v = it.value();
    const std::string value = v.is_string() ? detail::quote_literal(v.get<std::string>())
                              : v.is_boolean() ? (v.get<bool>() ? "true" : "false")
                                               : v.dump();
    parts.push_back(detail::quote_identifier(it.key()) + " = " + value);
  }
  return " WITH (" + detail::join(parts, ", ") + ")";
}

// How this spec's key columns sort, in the vocabulary the catalog reports
// (`column_order`), so the two can be compared directly. PostgreSQL's defaults
// are ASC NULLS LAST and DESC NULLS FIRST -- stated here rather than left
// implicit, because comparing an unstated default against a reported one is
// exactly where an equivalence check goes quietly wrong.
inline std::vector<std::string> index_order_terms(
    const std::vector<IndexColumn>& keys) {
  std::vector<std::string> out;
  for (const auto& k : keys) {
    const bool desc = k.direction == "desc";
    const std::string nulls =
        k.nulls.empty() ? (desc ? "first" : "last") : k.nulls;
    out.push_back(std::string(desc ? "desc" : "asc") + " nulls " + nulls);
  }
  return out;
}

// Would a backward scan of an index ordered `have` serve one ordered `want`?
//
// Only if EVERY key column is flipped. A btree reads backwards as a whole, so
// (a DESC, b DESC) answers (a ASC, b ASC) at the same cost -- but (a ASC,
// b DESC) answers neither, and treating that as equivalent would leave the
// database without the index the spec asked for while reporting success.
inline bool is_full_reverse(const std::vector<std::string>& have,
                            const std::vector<std::string>& want) {
  if (have.size() != want.size() || have.empty()) return false;
  for (std::size_t i = 0; i < have.size(); ++i) {
    const bool h_desc = have[i].rfind("desc", 0) == 0;
    const bool w_desc = want[i].rfind("desc", 0) == 0;
    if (h_desc == w_desc) return false;
  }
  return true;
}

// --- per-intent rules ------------------------------------------------------

// Defined below, after the rule that reaches for it: a partitioned parent
// refuses CREATE INDEX CONCURRENTLY, so the create_index rule hands off here.
inline void plan_partitioned_index(const Intent& in, const json& t, Plan& plan,
                                   std::vector<Step>& out, Step& parent_step);

// Likewise: add_primary_key and set_identity both COMPOSE with the NOT NULL
// recipe rather than restating it, because PostgreSQL refuses both over a
// nullable column and the recipe does that scan under a lock the application
// survives. One definition, so the two can never drift apart.
inline void plan_set_not_null(const Intent& in, const Observations& obs,
                              Plan& plan, std::vector<Step>& out);

// A step the dry run must NOT execute, because executing it there is the harm
// the recipe exists to avoid.
//
// The dry run applies every transactional step in ONE rolled-back transaction.
// A split recipe -- ADD ... NOT VALID, then VALIDATE in a transaction of its
// own -- is split so the exclusive lock of the first is not held across the
// scan of the second; in one transaction it is, on the live table, before every
// apply. Measured in the field on a 3 GB table under load: three seconds with
// no insert at all, every one of them before the job started.
//
// So the scan is not rehearsed. `leaves_gap` says whether a later step may
// fail in the dry run only because this one did not run (a SET NOT NULL that
// did not happen, a partition that was not attached): the dry run then reports
// such a failure as unverified rather than as a defect, as it does after a
// CREATE INDEX CONCURRENTLY. A VALIDATE leaves no gap -- nothing a later
// statement can see changes when it is skipped.
//
// What is lost, and said in the plan: a row that violates the constraint is
// found by the job, at this step, with the NOT VALID constraint already
// committed -- not before anything ran. The re-plan resumes from there.
// A step that needs an exclusive lock on a busy table, taken so that the
// application does not queue behind the REQUEST.
//
// A pending AccessExclusiveLock blocks every reader and writer that arrives
// after it, for as long as it waits. Measured in the field and reproduced on a
// 1.5 GB table with autovacuum running on it: ADD CONSTRAINT waited 1.05 s
// (deadlock_timeout, after which PostgreSQL cancels the autovacuum), and an
// insert that arrived meanwhile took 1 027 ms. With
//     LOCK TABLE t IN SHARE UPDATE EXCLUSIVE MODE
// first, in the same transaction, the step still waited 1.04 s -- but that
// lock conflicts with autovacuum and NOT with inserts and updates, so the
// worst insert was 30 ms, as before it. Once it is held autovacuum cannot
// start again, and the exclusive lock is then granted almost at once.
//
// That is the autovacuum case. The other is a long APPLICATION transaction,
// which the weaker lock passes straight through: there the exclusive statement
// waits with the application queued. So the step is also marked for the
// executor to run with a short lock timeout and retry (executor.h,
// run_exclusive): the application then queues for a fraction of a second at a
// time rather than for all of lock_timeout.
//
// The LOCK is written into the step, so the plan shows what will run.
inline void weaker_lock_first(Step& step, const std::vector<std::string>& sql_rels) {
  std::vector<std::string> sql;
  for (const auto& rel : sql_rels) {
    sql.push_back("LOCK TABLE " + rel + " IN SHARE UPDATE EXCLUSIVE MODE;");
  }
  sql.insert(sql.end(), step.sql.begin(), step.sql.end());
  step.sql = std::move(sql);
  step.detail["exclusive_retry"] = true;
  step.detail["weaker_lock_first"] = static_cast<long long>(sql_rels.size());
  step.why += ". SHARE UPDATE EXCLUSIVE is taken first: it waits out an autovacuum "
              "without queueing reads or writes, and the exclusive lock after it is "
              "asked for with a short timeout and retried";
}

namespace detail {
inline constexpr const char* kScanNotRehearsed =
    "the scan: the dry run runs in one transaction, where the lock of the step "
    "before would be held across it. A violating row is found when the job "
    "reaches this step";
inline constexpr const char* kNeedsTheScan =
    "it is cheap only because the scan before it proved the rows; in the dry "
    "run that scan did not run, so this would scan under its exclusive lock";

// A constraint by name, as the table's reading has it: absent, there and NOT
// VALID (an earlier attempt added it and failed at its VALIDATE), or valid.
enum class ConstraintState { kAbsent, kNotValid, kValid };
inline ConstraintState constraint_state(const json& table, const std::string& name) {
  const auto cs = table.find("constraints");
  if (cs == table.end() || !cs->is_object() || !cs->contains(name)) {
    return ConstraintState::kAbsent;
  }
  return (*cs)[name].value("validated", true) ? ConstraintState::kValid
                                              : ConstraintState::kNotValid;
}
}  // namespace detail

// Defined further down, with the dispatcher over the enabled modules.
inline ConstraintTraits constraint_traits(const Observations& obs, const std::string& qualified,
                                          std::string& decided_by);

// --- add_column with "fill": a NOT NULL column that has no default ---------
//
// ADD COLUMN ... NOT NULL without a default fails on the first existing row.
// The way through is known and has four parts, and an author asked to write
// them as four intents gets the one that matters wrong: nothing covers the
// rows inserted while the backfill runs. So it is one intent, and the plan is
// the whole recipe:
//
//   1. ADD COLUMN, nullable -- catalog-only -- and, in the SAME transaction, a
//      BEFORE INSERT OR UPDATE trigger that fills the column when it is null.
//      From this commit on no new row lacks a value, and an old row the
//      application touches gets one.
//   2. A paced backfill of the rows that were already there.
//   3. The set_not_null recipe: its scan finds every row filled.
//   4. The trigger dropped, or kept, as the specification says.
//
// ONE expression serves the trigger and the backfill, so they cannot disagree.
// Measured on 18.6: inside the trigger it is evaluated as
//     SELECT (<fill>) INTO NEW.col FROM (SELECT NEW.*) AS "<table>";
// which gives the row's columns the names they have in
//     UPDATE <table> SET col = (<fill>) ...
// bare or qualified by the table's own name. New rows were filled, an old row
// touched by an UPDATE was filled, and a value the application supplied was
// kept. CREATE TRIGGER took ShareRowExclusiveLock.
//
// Every part is resumable from the catalog alone -- the column, the trigger,
// rows still null, the temporary check -- so a job that fails partway is
// continued by applying the same specification again.
// "fill" as the planner uses it: the sources of one column's value, in the
// order they are tried. A plain expression over the row has no `from`.
//
// A LIST of sources means: the first that gives a value. Measured on 18.6:
// COALESCE over scalar subqueries stops at the first that is not null -- of
// 100 000 rows the second table was probed for the 50 000 the first had no
// value for -- so the trigger evaluates one COALESCE. The backfill does not
// probe row by row: it makes one JOINED pass per source, each over the rows
// still null, which PostgreSQL plans as a join per batch (measured, one
// source: 17.5 ms a batch of 5 000 against 30 ms for the subquery form).
//
// "Found" means a value: a row that is there with a NULL falls through to the
// next source, since NULL can never be the answer for a NOT NULL column.
namespace detail {
struct FillSource {
  std::string from, on, value;
  bool joined() const { return !from.empty(); }
  bool operator==(const FillSource&) const = default;
};
inline std::vector<FillSource> fill_sources(const json& body) {
  std::vector<FillSource> out;
  const auto it = body.find("fill");
  if (it == body.end()) return out;
  if (it->is_string()) {
    out.push_back(FillSource{"", "", it->get<std::string>()});
    return out;
  }
  for (const auto& src : *it) {
    if (src.is_string()) {
      out.push_back(FillSource{"", "", src.get<std::string>()});
    } else {
      out.push_back(FillSource{src.value("from", ""), src.value("on", ""),
                               src.value("value", "")});
    }
  }
  return out;
}
// Every piece of text a fill carries, for the checks made on the text itself.
inline std::string fill_text(const json& body) {
  std::string all;
  for (const auto& src : fill_sources(body)) all += src.from + " " + src.on + " " + src.value + " ";
  return all;
}
// One expression for the whole list, as the trigger evaluates it over the row.
inline std::string fill_expression(const std::vector<FillSource>& sources) {
  const auto one = [](const FillSource& src) {
    return src.joined() ? "(SELECT (" + src.value + ") FROM " + src.from + " WHERE " + src.on + ")"
                        : src.value;
  };
  if (sources.size() == 1 && !sources[0].joined()) return sources[0].value;
  std::vector<std::string> parts;
  for (const auto& src : sources) parts.push_back(one(src));
  return sources.size() == 1 ? parts[0] : "COALESCE(" + join(parts, ", ") + ")";
}
// A fill written as an expression that reads another table: a subquery. It is
// accepted, it is the natural way to say "true if a row exists", and it is
// probed row by row where the {"from", "on", "value"} form is a join for the
// whole batch. Found in the field: nothing said so, and the walk took hours.
inline bool fill_has_subquery(const json& body) {
  for (const auto& src : fill_sources(body)) {
    if (src.joined()) continue;
    std::string lower;
    for (const char ch : src.value) {
      lower += static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    for (std::size_t at = lower.find("select"); at != std::string::npos;
         at = lower.find("select", at + 1)) {
      const auto word = [&](std::size_t i) {
        return i < lower.size() &&
               (std::isalnum(static_cast<unsigned char>(lower[i])) || lower[i] == '_');
      };
      if ((at == 0 || !word(at - 1)) && !word(at + 6)) return true;
    }
  }
  return false;
}
inline void warn_about_looked_up_fills(const std::vector<const Intent*>& group,
                                       const std::string& qualified, Plan& plan) {
  std::vector<std::string> which;
  for (const auto* g : group) {
    if (fill_has_subquery(g->body)) which.push_back(g->body.value("column", ""));
  }
  if (which.empty()) return;
  plan.warnings.push_back(
      qualified + ": the fill of " + join(which, ", ") + " is a subquery, so it is "
      "evaluated row by row: once for every row the walk reads to find a batch, "
      "whether or not that row takes a value, and once more for every row it "
      "writes. On a large table that is the cost of the walk. A source written as "
      "{\"from\", \"on\", \"value\"} is planned as one join for the batch "
      "instead; it needs the other table to hold at most one row for each row of "
      "this one. \"paced\": false fills in a single statement where nothing else "
      "is using the table.");
}
// In words, for the plan.
inline std::string fill_described(const std::vector<FillSource>& sources) {
  std::vector<std::string> parts;
  for (const auto& src : sources) {
    parts.push_back(src.joined() ? "(" + src.value + ") from " + src.from + " on " + src.on
                                 : "(" + src.value + ")");
  }
  return join(parts, ", then ");
}
}  // namespace detail

// SEVERAL such columns on one table, written as consecutive intents, are
// planned as ONE recipe (filled_column_group, below): one trigger, one walk
// that sets them all, one validation scan. Planned one after the other they
// would rewrite every row once per column. Measured on 18.6, 6 million rows:
// one CHECK (a IS NOT NULL AND b IS NOT NULL), validated once, is enough for
// PostgreSQL to skip the scan for both columns -- "existing constraints on
// column ... are sufficient to prove that it does not contain nulls" -- and
// both SET NOT NULL ran in one statement in 4 ms, against 344 ms for a bare one.
namespace detail {
// The key a fill walks when the specification names none: a column of the
// primary key. Alone when the key is one column; of a composite key, the first
// column a module does not confine batches to (on a Citus table the walk goes
// within the distribution column, not along it). The backfill then walks the
// whole key in its order. INCLUDE columns are not key columns.
inline std::string default_fill_key(const Observations& obs, const std::string& qualified) {
  const auto& t = obs.table(qualified);
  const json indexes = t.value("indexes", json::object());
  std::string confined_by;
  const std::string confined = required_confinement(obs, qualified, confined_by);
  for (const auto& [name, ix] : indexes.items()) {
    (void)name;
    if (!ix.value("is_primary", false)) continue;
    const json cols = ix.value("columns", json::array());
    const auto keys = static_cast<std::size_t>(
        ix.value("key_column_count", static_cast<int>(cols.size())));
    for (std::size_t c = 0; c < keys && c < cols.size(); ++c) {
      if (!cols[c].is_string()) continue;
      if (keys > 1 && cols[c].get<std::string>() == confined) continue;
      return cols[c].get<std::string>();
    }
  }
  return {};
}
}  // namespace detail

inline void plan_add_columns_filled(const std::vector<const Intent*>& group,
                                    const Observations& obs, const ExecutorConfig& cfg,
                                    Plan& plan, std::vector<Step>& out) {
  const Intent& in = *group.front();
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const bool drop_after = in.body.value("after", "") == "drop_trigger";
  // One name for the trigger and its function, in the table's schema: the
  // first column's, so a single column is named exactly as it always was.
  const auto filler = in.table() + "_" + in.body.value("column", "") + "_laswell_fill";
  const auto sql_filler = detail::quote_identifier(in.schema()) + "." +
                          detail::quote_identifier(filler);
  const auto rel_alias = detail::quote_identifier(in.table());

  std::vector<std::string> names;
  for (const auto* g : group) names.push_back(g->body.value("column", ""));
  const std::string all_names = detail::join(names, ", ");

  const auto verdict = [&](Action a, const std::string& why, bool conflict = false) {
    Step s;
    s.kind = in.kind_name;
    s.action = a;
    s.why = why;
    if (conflict) plan.conflicts.push_back(why);
    out.push_back(std::move(s));
  };

  if (!t.value("exists", false)) {
    verdict(Action::kConflict,
            qualified + " does not exist, so " + all_names + " cannot be added to it", true);
    return;
  }
  const json columns = t.value("columns", json::object());
  // What is left to do for each column, read from the catalog.
  std::vector<const Intent*> missing, pending;  // not there; there or not, still nullable
  for (const auto* g : group) {
    const auto column = g->body.value("column", "");
    const auto type = g->body.value("type", "");
    if (!columns.contains(column)) {
      missing.push_back(g);
      pending.push_back(g);
      continue;
    }
    const auto existing_type = columns[column].value("type", "");
    if (existing_type != type && !type.empty()) {
      verdict(Action::kConflict,
              qualified + "." + column + " exists as " + existing_type +
                  ", spec declares " + type, true);
      return;
    }
    if (!columns[column].value("not_null", false)) pending.push_back(g);
  }
  const json triggers = t.value("triggers", json::object());
  const bool has_trigger = triggers.contains(filler);

  const auto drop_filler = [&](const std::string& why) {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kRequired;
    s.own_transaction = true;
    s.lock = "AccessExclusiveLock on " + qualified + ", briefly";
    s.sql.push_back("DROP TRIGGER " + detail::quote_identifier(filler) + " ON " + sql_rel + ";");
    s.sql.push_back("DROP FUNCTION " + sql_filler + "();");
    s.why = why;
    s.detail["trigger"] = filler;
    weaker_lock_first(s, {sql_rel});
    out.push_back(std::move(s));
  };

  // Already NOT NULL: the recipe finished, or all of it but its last step.
  if (pending.empty()) {
    if (drop_after && has_trigger) {
      drop_filler(all_names + (group.size() == 1 ? " is" : " are") +
                  " NOT NULL and the trigger that filled " +
                  (group.size() == 1 ? "it" : "them") +
                  " is still there: an earlier attempt stopped before dropping it");
    } else if (group.size() == 1) {
      verdict(Action::kSatisfied, "column already present as " +
                                      columns[names[0]].value("type", "") + " NOT NULL");
    } else {
      verdict(Action::kSatisfied, "columns " + all_names + " already present, NOT NULL");
    }
    return;
  }

  // The walk needs a unique key. The primary key, unless the spec names one.
  std::string key = in.body.value("key", "");
  if (key.empty()) {
    key = detail::default_fill_key(obs, qualified);
    if (key.empty()) {
      verdict(Action::kConflict,
              qualified + " has no primary key to walk while filling " +
                  all_names + ". Name in \"key\" a column that is unique, or "
                  "that a unique index over NOT NULL columns contains.", true);
      return;
    }
  }

  // Step 1. The columns and the trigger commit together, so there is no moment
  // at which a column exists and a new row can arrive without a value.
  if (!missing.empty() || !has_trigger) {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kRequired;
    s.own_transaction = true;
    for (const auto* g : missing) {
      const auto c = detail::quote_identifier(g->body.value("column", ""));
      s.sql.push_back("ALTER TABLE " + sql_rel + " ADD COLUMN " + c + " " +
                      g->body.value("type", "") + ";");
      s.sql.push_back("COMMENT ON COLUMN " + sql_rel + "." + c + " IS " +
                      detail::quote_literal(g->body.value("comment", "")) + ";");
    }
    std::string every_fill;
    for (const auto* g : group) every_fill += detail::fill_text(g->body);
    std::string tag = "laswell_fill";
    while (every_fill.find("$" + tag + "$") != std::string::npos) tag += "_";
    std::string body;
    for (const auto* g : group) {
      const auto c = detail::quote_identifier(g->body.value("column", ""));
      body += "  IF NEW." + c + " IS NULL THEN\n    SELECT (" +
              detail::fill_expression(detail::fill_sources(g->body)) +
              ") INTO NEW." + c + " FROM (SELECT NEW.*) AS " + rel_alias + ";\n  END IF;\n";
    }
    s.sql.push_back("CREATE OR REPLACE FUNCTION " + sql_filler +
                    "() RETURNS trigger LANGUAGE plpgsql AS $" + tag + "$\nBEGIN\n" + body +
                    "  RETURN NEW;\nEND\n$" + tag + "$;");
    if (!has_trigger) {
      s.sql.push_back("CREATE TRIGGER " + detail::quote_identifier(filler) +
                      " BEFORE INSERT OR UPDATE ON " + sql_rel +
                      " FOR EACH ROW EXECUTE FUNCTION " + sql_filler + "();");
    }
    const bool plural = group.size() > 1;
    s.lock = missing.empty()
                 ? "ShareRowExclusiveLock on " + qualified + " -- blocks writes, not reads"
                 : "AccessExclusiveLock on " + qualified +
                       ", briefly: a nullable column with no default is catalog-only";
    s.why = missing.empty()
        ? std::string(plural ? "the columns are" : "the column is") +
              " there, nullable, without the trigger that fills " + (plural ? "them" : "it") +
              ": an earlier attempt was interrupted, or " + (plural ? "they were" : "the column was") +
              " added by hand. The trigger first, so no row arrives without a value while "
              "the rest runs"
        : std::string("step 1: ") +
              (plural ? std::to_string(group.size()) + " columns are added nullable"
                      : "the column is added nullable") +
              " -- catalog-only, no rewrite -- and, in the same transaction, " +
              (plural ? "ONE trigger that fills them" : "a trigger that fills it") +
              " for every row inserted or updated from this commit on. NOT NULL comes "
              "last, when every row has a value";
    s.detail["trigger"] = filler;
    s.detail["columns"] = names;
    s.detail["expected"] = "metadata only, no table rewrite";
    weaker_lock_first(s, {sql_rel});
    out.push_back(std::move(s));
  }

  // What the steps above leave, for the recipes composed below: they are
  // planned against the columns as they will be, not as they are.
  Observations after = obs;
  for (const auto* g : missing) {
    after.tables[qualified]["columns"][g->body.value("column", "")] =
        json{{"type", g->body.value("type", "")}, {"not_null", false}};
  }
  after.tables[qualified]["triggers"][filler] = json::object();

  // Step 2. The rows that were already there. Every pass is resumable: its
  // predicate selects only rows in which something is still null.
  //
  // Columns filled from ONE expression each share ONE walk, whatever their
  // number. A list of sources is a pass per source, in order, each a join over
  // the rows still null -- and columns whose source at the same position is
  // the same table found the same way share that pass too.
  std::vector<std::string> not_null_terms, set_not_null_terms;
  std::size_t rounds = 0;
  bool simple = pending.size() == 1;  // one column, one plain expression: as it always was
  for (const auto* g : pending) {
    const auto c = detail::quote_identifier(g->body.value("column", ""));
    not_null_terms.push_back(c + " IS NOT NULL");
    set_not_null_terms.push_back("ALTER COLUMN " + c + " SET NOT NULL");
    const auto sources = detail::fill_sources(g->body);
    rounds = std::max(rounds, sources.size());
    if (sources.size() != 1 || sources[0].joined()) simple = false;
  }
  for (std::size_t round = 0; round < rounds; ++round) {
    // The passes of this round, in the order their first column was written.
    std::vector<std::pair<detail::FillSource, std::vector<const Intent*>>> passes;
    for (const auto* g : pending) {
      const auto sources = detail::fill_sources(g->body);
      if (round >= sources.size()) continue;
      detail::FillSource where{sources[round].from, sources[round].on, ""};
      auto it = std::find_if(passes.begin(), passes.end(),
                             [&](const auto& p) { return p.first == where; });
      if (it == passes.end()) {
        passes.emplace_back(where, std::vector<const Intent*>{});
        it = passes.end() - 1;
      }
      it->second.push_back(g);
    }
    for (const auto& [where, cols] : passes) {
      json set = json::object();
      std::vector<std::string> terms, what;
      for (const auto* g : cols) {
        const auto column = g->body.value("column", "");
        const auto c = rel_alias + "." + detail::quote_identifier(column);
        const auto value = detail::fill_sources(g->body)[round].value;
        // Never over a value already there: one the application wrote, or an
        // earlier source gave. Only the single-expression, single-column walk
        // needs no such care, since its predicate is that column being null.
        set[column] = simple ? "(" + value + ")" : "COALESCE(" + c + ", (" + value + "))";
        terms.push_back(where.joined() ? "(" + c + " IS NULL AND (" + value + ") IS NOT NULL)"
                                       : c + " IS NULL");
        what.push_back(column);
      }
      Intent bf;
      bf.kind = IntentKind::kBackfill;
      bf.kind_name = "backfill";
      bf.ordinal = in.ordinal;
      bf.body = json{{"schema", in.schema()}, {"table", in.table()}, {"key", key}, {"set", set}};
      // The trigger made in step 1 fills every row inserted from here on, so
      // this walk need not go past the highest key there is when it starts.
      // Not part of the specification's language: plan_backfill reads it.
      bf.body["new_rows_are_filled"] = true;
      if (!in.body.value("paced", true)) bf.body["paced"] = false;
      if (where.joined()) {
        bf.body["from"] = where.from;
        bf.body["where"] = "(" + where.on + ") AND (" + detail::join(terms, " OR ") + ")";
      } else {
        bf.body["where"] = detail::join(terms, " OR ");
      }
      const auto before = out.size();
      plan_backfill(bf, after, cfg, plan, out);
      for (std::size_t i = before; i < out.size(); ++i) {
        if (out[i].action == Action::kConflict) return;  // said by the backfill itself
        if (rounds > 1 || where.joined()) {
          out[i].detail["fill_source"] = round + 1;
          out[i].why = "source " + std::to_string(round + 1) + " of " + std::to_string(rounds) +
                       " for " + detail::join(what, ", ") +
                       (where.joined() ? ": joined to " + where.from + " on " + where.on
                                       : ": an expression over the row") +
                       ", over the rows still null. " + out[i].why;
        }
      }
    }
  }

  // Step 3. NOT NULL, by the recipe whose scan runs under a lock the
  // application works through.
  std::string traits_by;
  const auto traits = constraint_traits(after, qualified, traits_by);
  const bool one_scan = pending.size() > 1 &&
                        !(traits.answered && !traits.separate_validation);
  if (!one_scan) {
    // One column -- or a table whose vendor allows no separate VALIDATE, where
    // each column goes through the recipe that knows what to do about that.
    for (const auto* g : pending) {
      Intent nn;
      nn.kind = IntentKind::kSetNotNull;
      nn.kind_name = "set_not_null";
      nn.ordinal = in.ordinal;
      nn.body = json{{"schema", in.schema()}, {"table", in.table()},
                     {"column", g->body.value("column", "")}};
      plan_set_not_null(nn, after, plan, out);
    }
  } else {
    // Several columns, ONE scan: a single check over all of them proves each
    // (measured, above), so they are set NOT NULL in one statement after it.
    const auto check = in.table() + "_" + in.body.value("column", "") + "_laswell_nn";
    const auto sql_check = detail::quote_identifier(check);
    const auto have = detail::constraint_state(t, check);
    const auto make = [&](const std::string& sql, const std::string& lock,
                          const std::string& why) {
      Step s;
      s.kind = "set_not_null";
      s.txn_class = TxnClass::kRequired;
      s.own_transaction = true;
      s.sql.push_back(sql);
      s.lock = lock;
      s.why = why;
      s.detail["columns"] = names;
      s.detail["qualified"] = qualified;
      if (sql.find("VALIDATE CONSTRAINT") == std::string::npos) weaker_lock_first(s, {sql_rel});
      out.push_back(std::move(s));
    };
    if (have == detail::ConstraintState::kAbsent) {
      make("ALTER TABLE " + sql_rel + " ADD CONSTRAINT " + sql_check + " CHECK (" +
               detail::join(not_null_terms, " AND ") + ") NOT VALID;",
           "AccessExclusiveLock, briefly: reads and writes wait while it is "
           "requested and held; NOT VALID means no scan",
           "one check over all " + std::to_string(pending.size()) + " columns, NOT VALID: "
           "no scan, so the exclusive lock is held for the catalog change only");
    }
    if (have != detail::ConstraintState::kValid) {
      make("ALTER TABLE " + sql_rel + " VALIDATE CONSTRAINT " + sql_check + ";",
           "ShareUpdateExclusiveLock -- does NOT block reads or writes",
           "the ONE scan for all " + std::to_string(pending.size()) + " columns, under a "
           "lock that lets the application keep working. Its own transaction, or the "
           "lock of the step before would be held across it");
      do_not_rehearse(out.back(), detail::kScanNotRehearsed, /*leaves_gap=*/false);
    }
    make("ALTER TABLE " + sql_rel + " " + detail::join(set_not_null_terms, ", ") + ";",
         "AccessExclusiveLock, but no scan",
         "still an exclusive lock, but PostgreSQL skips the scan for every column: "
         "the validated check proves each has no nulls (measured: both of two "
         "columns in one statement, 4 ms on 6 million rows, against 344 ms for one "
         "bare SET NOT NULL)");
    if (have != detail::ConstraintState::kValid) {
      do_not_rehearse(out.back(), detail::kNeedsTheScan, /*leaves_gap=*/true);
    }
    make("ALTER TABLE " + sql_rel + " DROP CONSTRAINT " + sql_check + ";",
         "AccessExclusiveLock, briefly",
         "the check is redundant once the columns are NOT NULL, and a redundant "
         "constraint costs time on every insert");
  }

  std::vector<std::string> sources;
  bool any_joined = false;
  for (const auto* g : group) {
    const auto list = detail::fill_sources(g->body);
    for (const auto& src : list) any_joined = any_joined || src.joined();
    sources.push_back(g->body.value("column", "") + " from " + detail::fill_described(list));
  }
  if (any_joined) {
    plan.warnings.push_back(
        "a source's \"on\" must match at most one row of its table. The trigger "
        "takes the value by a subquery and FAILS the write when two rows match "
        "(\"more than one row returned by a subquery\"); the backfill joins, "
        "and takes one of them without saying which. A unique key on what "
        "\"on\" compares is what makes the two agree. The value is copied when "
        "the row is written: a later change in the other table does not follow.");
  }
  plan.warnings.push_back(
      qualified + ": " + detail::join(sources, "; ") + " -- filled by trigger " + filler +
      " for rows written from step 1 on and by a backfill for the rest. A row for "
      "which no source gives a value stays null, and the VALIDATE before SET NOT NULL "
      "then fails on it: the job stops there with the column nullable and the "
      "trigger in place, and the same specification resumes once the row is "
      "repaired. The dry run does not look for such a row.");
  plan.warnings.push_back(
      "trigger " + filler + " and its function are created by this plan in schema " +
      in.schema() + ", and run as the role writing the row: names inside an "
      "expression resolve through that role's search_path, so qualify what it "
      "calls. The row's own columns are written bare or as " + in.table() + ".<column>.");

  // Step 4.
  if (drop_after) {
    drop_filler("last step: NOT NULL is set and the application writes " +
                std::string(group.size() == 1 ? "the column" : "the columns") +
                " itself (\"after\": \"drop_trigger\"), so the trigger and its function "
                "go. An insert that does not supply " +
                (group.size() == 1 ? "it" : "them") + " fails from here on");
  } else {
    plan.warnings.push_back(
        "trigger " + filler + " STAYS (\"after\": \"keep_trigger\"): it runs on "
        "every insert and update of " + qualified + " until a later specification "
        "drops it with drop_trigger and drop_function.");
  }
}

// Which consecutive add_column intents with "fill" are planned as one recipe:
// same table, same "after", same "key". Returns, for the intent at `first`,
// the intents planned with it (itself first).
//
// Not merged, and so planned one after the other, where one column's
// expression names another column of the group: the trigger fills in order,
// so the second expression would see the first column filled, while one
// UPDATE evaluates every expression against the row as it was. One after the
// other is the only reading under which the trigger and the backfill agree.
inline std::vector<const Intent*> filled_column_group(const Spec& spec, std::size_t first) {
  std::vector<const Intent*> group;
  const Intent& lead = spec.intents[first];
  if (lead.kind != IntentKind::kAddColumn || !lead.body.contains("fill")) return group;
  group.push_back(&lead);
  // A column with a default has no trigger and no NOT NULL recipe to share,
  // but it has a walk, and that is shared among columns of its own kind.
  const auto defaulted = [](const Intent& i) {
    return i.body.contains("default") && !i.body["default"].is_null();
  };
  const auto names_word = [](const std::string& text, const std::string& word) {
    std::size_t at = 0;
    const auto ident = [](char ch) {
      return std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_';
    };
    while ((at = text.find(word, at)) != std::string::npos) {
      const bool left = at == 0 || !ident(text[at - 1]);
      const bool right = at + word.size() >= text.size() || !ident(text[at + word.size()]);
      if (left && right) return true;
      ++at;
    }
    return false;
  };
  for (std::size_t i = first + 1; i < spec.intents.size(); ++i) {
    const Intent& next = spec.intents[i];
    if (next.kind != IntentKind::kAddColumn || !next.body.contains("fill")) break;
    if (defaulted(next) != defaulted(lead)) break;
    if (next.qualified_table() != lead.qualified_table()) break;
    if (next.body.value("after", "") != lead.body.value("after", "")) break;
    if (next.body.value("key", "") != lead.body.value("key", "")) break;
    if (next.body.value("paced", true) != lead.body.value("paced", true)) break;
    bool entangled = false;
    for (const auto* g : group) {
      if (names_word(detail::fill_text(next.body), g->body.value("column", "")) ||
          names_word(detail::fill_text(g->body), next.body.value("column", ""))) {
        entangled = true;
      }
    }
    if (entangled) break;
    group.push_back(&next);
  }
  return group;
}

// --- add_column with "default" AND "fill" ------------------------------------
//
// Where most rows keep one value, the column is added NOT NULL with that value
// as its default: catalog-only (measured, a non-volatile default), and every
// existing row reads it without being rewritten. What is left is to write the
// rows whose value DIFFERS -- and only those, so the walk reads the table once
// and writes, logs and leaves dead rows for the exceptions alone.
//
// There is nothing after it: no check, no validation scan, no SET NOT NULL.
// The one exclusive lock is the ADD COLUMN, taken BEFORE the walk, so it never
// lands behind the autovacuum a backfill provokes.
//
// No trigger (decided with the form): a row written after the column exists
// gets the default unless the application supplies a value. So the walk
// touches a row only while it still HOLDS the default -- a value the
// application wrote is never overwritten -- and a row no source has a value
// for keeps the default.
//
// Several such columns on one table, written as consecutive intents, share ONE
// walk: it selects a row when ANY of them still holds its default and has
// another value to take, and writes each column only where that is so for it.
inline void plan_defaulted_fill(const std::vector<const Intent*>& group,
                                const Observations& obs, const ExecutorConfig& cfg,
                                Plan& plan, std::vector<Step>& out) {
  const Intent& in = *group.front();
  const auto qualified = in.qualified_table();
  const auto rel = detail::quote_identifier(in.table());

  std::string key = in.body.value("key", "");
  if (key.empty()) {
    key = detail::default_fill_key(obs, qualified);
    if (key.empty()) {
      Step s;
      s.kind = in.kind_name;
      s.action = Action::kConflict;
      s.why = qualified + " has no primary key to walk while filling " +
              in.body.value("column", "") + ". Name in \"key\" a column that is "
              "unique, or that a unique index over NOT NULL columns contains.";
      plan.conflicts.push_back(s.why);
      out.push_back(std::move(s));
      return;
    }
  }

  // One joined source, the same for every column, is a join. Anything else is
  // one pass over the expression a trigger would use -- a COALESCE over the
  // sources: with a default in the column, "still to do" cannot be told apart
  // from "an earlier source gave the default's own value", so the sources
  // cannot be walked one after the other as they are without a default.
  const auto first_sources = detail::fill_sources(in.body);
  bool join = first_sources.size() == 1 && first_sources[0].joined();
  for (const auto* g : group) {
    const auto src = detail::fill_sources(g->body);
    if (src.size() != 1 || !src[0].joined() || src[0].from != first_sources[0].from ||
        src[0].on != first_sources[0].on) {
      join = false;
    }
  }

  // Each value is wanted three times per column -- is there one, does it differ
  // from the default, and the value itself -- and by the SELECT that finds the
  // batch as well as by the UPDATE. Pasted wherever it is wanted, an
  // expression that is a lookup in another table was evaluated fourteen times
  // per row for two columns (found in the field: 55 buffers a row). So unless
  // the source is a join, which names a column of the joined row and costs
  // nothing to repeat, each value is computed ONCE per row and per statement
  // and named: by a LATERAL item in the SELECT, and by a sub-select in the SET
  // of the UPDATE (plan_backfill, `computed`). OFFSET 0 is what keeps
  // PostgreSQL from flattening the names back into copies of the expression.
  const std::string fill_alias = detail::quote_identifier("laswell_fill");
  json set = json::object();
  std::vector<std::string> any, any_named, described, named_values, taken, columns_set;
  for (std::size_t n = 0; n < group.size(); ++n) {
    const auto* g = group[n];
    const auto column = g->body.value("column", "");
    const auto c = rel + "." + detail::quote_identifier(column);
    const auto dflt = "(" + g->body.value("default", "") + ")";
    const auto sources = detail::fill_sources(g->body);
    const std::string value = join ? sources[0].value : detail::fill_expression(sources);
    // "Still holds the default, and there is another value to take."
    const std::string differs = c + " IS NOT DISTINCT FROM " + dflt + " AND (" + value +
                                ") IS NOT NULL AND (" + value + ") IS DISTINCT FROM " + dflt;
    // Alone, the walk's predicate IS that condition. Among several, a row is
    // selected for any of them, so each column is written only where it holds
    // for THAT column.
    set[column] = group.size() == 1
                      ? "(" + value + ")"
                      : "CASE WHEN " + differs + " THEN (" + value + ") ELSE " + c + " END";
    any.push_back(group.size() == 1 ? differs : "(" + differs + ")");
    described.push_back(column + " (default " + dflt + ") from " +
                        detail::fill_described(sources));

    const std::string name = detail::quote_identifier("v" + std::to_string(n + 1));
    const std::string v = fill_alias + "." + name;
    const std::string differs_named = c + " IS NOT DISTINCT FROM " + dflt + " AND " + v +
                                      " IS NOT NULL AND " + v + " IS DISTINCT FROM " + dflt;
    named_values.push_back("(" + value + ") AS " + name);
    any_named.push_back(group.size() == 1 ? differs_named : "(" + differs_named + ")");
    taken.push_back("CASE WHEN " + differs_named + " THEN " + v + " ELSE " + c + " END");
    columns_set.push_back(detail::quote_identifier(column));
  }
  Intent bf;
  bf.kind = IntentKind::kBackfill;
  bf.kind_name = "backfill";
  bf.ordinal = in.ordinal;
  bf.body = json{{"schema", in.schema()}, {"table", in.table()}, {"key", key}, {"set", set}};
  if (join) {
    bf.body["from"] = first_sources[0].from;
    bf.body["where"] = "(" + first_sources[0].on + ") AND " +
                       (group.size() == 1 ? any[0] : "(" + detail::join(any, " OR ") + ")");
  } else {
    bf.body["where"] = detail::join(any, " OR ");
    const std::string once =
        "(SELECT " + detail::join(named_values, ", ") + " OFFSET 0) AS " + fill_alias;
    bf.body["computed"] = "LATERAL " + once;
    bf.body["select_where"] = detail::join(any_named, " OR ");
    // One column: the rows the SELECT locked are the rows that take the value.
    // Several: each is written only where it holds for that column, from the
    // values named once.
    bf.body["apply_set"] =
        group.size() == 1
            ? columns_set[0] + " = " + set[group[0]->body.value("column", "")].get<std::string>()
            : "(" + detail::join(columns_set, ", ") + ") = (SELECT " +
                  detail::join(taken, ", ") + " FROM " + once + ")";
    // For the one statement over the whole table ("paced": false).
    bf.body["single_columns"] = columns_set;
    bf.body["single_values"] = taken;
  }
  if (!in.body.value("paced", true)) bf.body["paced"] = false;
  const auto before = out.size();
  plan_backfill(bf, obs, cfg, plan, out);
  for (std::size_t i = before; i < out.size(); ++i) {
    if (out[i].action == Action::kConflict) return;
    out[i].why = "only the rows whose value differs from the default are written: " +
                 detail::join(described, "; ") + ". " + out[i].why;
  }
  detail::warn_about_looked_up_fills(group, qualified, plan);
  plan.warnings.push_back(
      qualified + ": " + detail::join(described, "; ") + " -- NOT NULL with " +
      (group.size() == 1 ? "its default" : "their defaults") + " from the first "
      "step, and no trigger is created. A row written from then on gets the default "
      "unless the application supplies a value; the backfill writes a column only while "
      "it still holds the default, so a value the application wrote is kept -- and a "
      "row it deliberately set to the default is indistinguishable from one it never "
      "set, and is given the computed value. A row no source has a value for keeps "
      "the default.");
}

inline void plan_add_column_plain(const Intent& in, const Observations& obs, Plan& plan,
                                  std::vector<Step>& out);

// Consecutive add_column intents with a default AND a fill, as one recipe:
// every column added as any defaulted column is -- or found already there --
// and then ONE walk.
inline void plan_add_columns_defaulted(const std::vector<const Intent*>& group,
                                       const Observations& obs, const ExecutorConfig& cfg,
                                       Plan& plan, std::vector<Step>& out) {
  const auto before = out.size();
  Observations after = obs;
  for (const auto* g : group) {
    plan_add_column_plain(*g, obs, plan, out);
    after.tables[g->qualified_table()]["columns"][g->body.value("column", "")] =
        json{{"type", g->body.value("type", "")}, {"not_null", true}};
  }
  for (std::size_t i = before; i < out.size(); ++i) {
    if (out[i].action == Action::kConflict) return;
  }
  plan_defaulted_fill(group, after, cfg, plan, out);
}


inline void plan_add_column(const Intent& in, const Observations& obs,
                            const ExecutorConfig& cfg, Plan& plan,
                            std::vector<Step>& out) {
  const bool has_fill = in.body.contains("fill");
  const bool has_default = in.body.contains("default") && !in.body["default"].is_null();
  if (has_fill && !has_default) {
    plan_add_columns_filled({&in}, obs, cfg, plan, out);
    return;
  }
  const auto before = out.size();
  plan_add_column_plain(in, obs, plan, out);
  if (!has_fill) return;
  // With a default AND a fill: the column as any defaulted column is added --
  // or found already there, when an earlier attempt stopped during the walk --
  // and then the walk, which is its own predicate and so simply runs again.
  for (std::size_t i = before; i < out.size(); ++i) {
    if (out[i].action == Action::kConflict) return;
  }
  Observations after = obs;
  after.tables[in.qualified_table()]["columns"][in.body.value("column", "")] =
      json{{"type", in.body.value("type", "")}, {"not_null", true}};
  plan_defaulted_fill({&in}, after, cfg, plan, out);
}

namespace detail {
// Whether an SQL expression calls anything: a parenthesis outside a quoted
// string. "now()" and "gen_random_uuid()" do; "0", "'a (b)'" and "true" do not.
inline bool calls_a_function(const std::string& expr) {
  bool quoted = false;
  for (const char c : expr) {
    if (c == '\'') quoted = !quoted;
    if (c == '(' && !quoted) return true;
  }
  return false;
}
}  // namespace detail

inline void plan_add_column_plain(const Intent& in, const Observations& obs, Plan& plan,
                                  std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto column = in.body.value("column", "");
  const auto type = in.body.value("type", "");
  const bool nullable = in.body.value("nullable", true);
  const bool has_default = in.body.contains("default") && !in.body["default"].is_null();

  step.txn_class = TxnClass::kRequired;  // the ALTER and its COMMENT are one unit
  step.lock = "AccessExclusiveLock";

  if (!t.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = qualified + " does not exist";
    plan.conflicts.push_back(qualified + " does not exist, so " + column +
                             " cannot be added to it");
    return;
  }

  const auto& columns = t.value("columns", json::object());
  if (columns.contains(column)) {
    const auto& existing = columns[column];
    const auto existing_type = existing.value("type", "");
    // Compared on the resolved type name from format_type(), not on the
    // spec's spelling: "varchar" and "character varying" are the same type
    // and must not read as a conflict.
    if (existing_type != type && !type.empty()) {
      step.action = Action::kConflict;
      step.why = qualified + "." + column + " exists as " + existing_type +
                 ", spec declares " + type;
      plan.conflicts.push_back(step.why);
      return;
    }
    if (existing.value("not_null", false) && nullable) {
      step.action = Action::kConflict;
      step.why = qualified + "." + column + " exists as NOT NULL, spec declares nullable";
      plan.conflicts.push_back(step.why);
      return;
    }
    step.action = Action::kSatisfied;
    step.why = "column already present as " + existing_type +
               (existing.value("not_null", false) ? " NOT NULL" : " NULL");
    return;
  }

  // Views never block an ADD COLUMN -- measured, spike S14 -- so nothing is
  // rebuilt here. What is worth saying is the opposite: the new column reaches
  // NONE of them, including any written as SELECT *, because the star is
  // expanded at creation and the column list stored. Nothing errors, and the
  // column simply is not there through the view the application reads.
  const json dependent = t.value("dependent_views", json::object());
  if (!dependent.empty()) {
    std::vector<std::string> names;
    for (const auto& [n, v] : dependent.items()) {
      (void)v;
      names.push_back(n);
    }
    plan.warnings.push_back(
        qualified + "." + column + " will not be visible through " +
        std::to_string(names.size()) + " view(s) that read this table: " +
        detail::join(names, ", ") +
        ". A view stores its column list when it is created -- SELECT * is "
        "expanded then and there -- so adding a column never reaches one. "
        "Expose it with a replace_view intent per view that should carry it; "
        "PostgreSQL will not warn, and the column will simply be absent for "
        "anything reading through the view.");
  }

  std::string sql = "ALTER TABLE " + sql_rel + " ADD COLUMN " + detail::quote_identifier(column) + " " + type;
  if (has_default) {
    sql += " DEFAULT " + in.body["default"].get<std::string>();
  }
  if (!nullable) sql += " NOT NULL";
  step.sql.push_back(sql + ";");
  step.sql.push_back("COMMENT ON COLUMN " + sql_rel + "." + detail::quote_identifier(column) + " IS " +
                     detail::quote_literal(in.body.value("comment", "")) + ";");

  // Measured 2026-09-05 on 18.6 (spike S8): a non-volatile default is
  // metadata-only, INCLUDING when the column is NOT NULL. A volatile default
  // rewrites the table. The general caution against one-step NOT NULL applies
  // to NOT NULL *without* a default -- which fails outright if any row is null
  // -- and to volatile defaults.
  if (!nullable && !has_default) {
    step.action = Action::kConflict;
    step.why = "NOT NULL with no default requires every existing row to be non-null";
    plan.conflicts.push_back(
        qualified + "." + column +
        " is declared NOT NULL with no default; on a non-empty table that "
        "fails outright. Give the value as \"fill\" -- one expression over the "
        "row's own columns, with \"after\" saying what becomes of the trigger -- "
        "and the plan adds the column nullable, fills new rows by trigger and "
        "existing ones by a paced backfill, and sets NOT NULL last. Or give a "
        "\"default\", which is catalog-only.");
    return;
  }

  // What is known of the default is its text. A constant is catalog-only
  // (measured), and so is a call to a function that is not volatile -- now()
  // did not rewrite. A VOLATILE one rewrites the table under
  // AccessExclusiveLock: measured, gen_random_uuid() changed the relfilenode.
  // Which a function is, is in pg_proc and not in the text, and this does not
  // guess from a name: it stops claiming, and says how to find out.
  const std::string default_text =
      has_default ? (in.body["default"].is_string() ? in.body["default"].get<std::string>()
                                                    : in.body["default"].dump())
                  : std::string();
  const bool calls = has_default && detail::calls_a_function(default_text);
  step.why = !has_default ? "column absent; nullable with no default is catalog-only"
             : !calls     ? "column absent; a constant default is catalog-only on PG 11+"
                          : "column absent; the default calls a function, and is "
                            "catalog-only on PG 11+ only if that function is not volatile";
  step.detail["expected"] = calls ? "metadata only, unless the default is volatile"
                                  : "metadata only, no table rewrite";
  if (calls) {
    plan.warnings.push_back(
        qualified + "." + column + " takes the default " + default_text +
        ", which calls a function. PostgreSQL keeps a default in the catalog when "
        "it is not volatile -- measured: a constant, and now() -- and REWRITES the "
        "whole table under AccessExclusiveLock when it is: measured, "
        "gen_random_uuid(). pg_laswell does not know which this is. "
        "SELECT proname, provolatile FROM pg_proc WHERE proname = '<the function>' "
        "says: 'v' is volatile. For a volatile value on a table of any size, add "
        "the column without the default and give the value as \"fill\".");
  }
}

// Applies a planned step's effect to the projected catalog, so that later
// intents in the same spec are planned against the state their predecessors
// will have produced.
//
// Without this, the commonest spec there is -- add a column, then backfill it
// -- refuses, because the backfill is measured against a catalog in which the
// column does not exist yet. Intents are ORDERED, and each one must be planned
// against the state after the ones before it. The planner still does not
// REORDER intents; it only accounts for the order the author chose.
// The index a key brings with it, as the catalog would report it once the key
// exists: PostgreSQL names it after the constraint. A later intent in the same
// specification reads `indexes`, and a key that projected only a constraint
// left it looking at a table without one -- a foreign key on the leading column
// of a primary key declared two intents above was warned to have no index.
// Measured on 18.6: the index of a key WITHOUT OVERLAPS is gist, and unique.
inline void project_key_index(json& table, const std::string& name, const json& columns,
                              bool primary, bool without_overlaps, int ordinal) {
  if (name.empty() || !columns.is_array() || columns.empty()) return;
  json order = json::array(), opclasses = json::array();
  for (std::size_t i = 0; i < columns.size(); ++i) {
    order.push_back("asc nulls last");
    opclasses.push_back("");
  }
  table["indexes"][name] =
      json{{"is_valid", true},
           {"is_unique", true},
           {"is_primary", primary},
           {"leading_column", columns[0]},
           {"columns", columns},
           {"key_column_count", static_cast<int>(columns.size())},
           {"column_order", order},
           {"column_opclasses", opclasses},
           {"method", without_overlaps ? "gist" : "btree"},
           {"predicate", ""},
           {"options", json::array()},
           {"has_expressions", false},
           {"constraint_backed", true},
           {"definition", "(planned by step " + std::to_string(ordinal) + ")"},
           {"projected_by_step", ordinal}};
}

inline void project(const Intent& in, const Step& step, Observations& projected) {
  if (step.action != Action::kApply) return;
  // A text search configuration made by the generic create_object, which has
  // no object of its own to project into: set_text_search_mapping reads this
  // slot, and without it a mapping could not follow the configuration it is
  // for in one specification -- reported from the field as the first thing
  // anyone writes. What the new configuration maps is not known here (it is a
  // COPY of another, in SQL the planner does not parse), so it is marked as
  // made by this specification and planned without comparing.
  if ((in.kind == IntentKind::kCreateObject || in.kind == IntentKind::kDropObject) &&
      in.body.value("object_type", "") == "TEXT SEARCH CONFIGURATION") {
    auto name = in.body.value("name", "");
    const auto schema = in.body.value("schema", "");
    if (!schema.empty() && name.find('.') == std::string::npos) name = schema + "." + name;
    if (name.find('.') != std::string::npos) {
      projected.objects["tsconfig:" + name] =
          in.kind == IntentKind::kCreateObject
              ? json{{"exists", true}, {"created_in_spec", true}}
              : json{{"exists", false}};
    }
    return;
  }
  // Non-relation objects are keyed by name, not by schema.table, and they are
  // projected FIRST -- the tables guard below would return early for every one
  // of them, which made all of this dead code until a test looked.
  const auto object_key = object_key_for(in);
  if (!object_key.empty()) {
    const auto oq = in.body.value("schema", "") + "." + in.body.value("name", "");
    switch (in.kind) {
      case IntentKind::kCreateSchema:
        projected.objects[object_key] =
            json{{"exists", true}, {"kind", "schema"},
                 {"contains", json::array()}, {"depended_on_by", json::array()}};
        return;
      case IntentKind::kCreateExtension:
        projected.objects[object_key] =
            json{{"exists", true}, {"kind", "extension"}, {"created_in_spec", true},
                 {"depended_on_by", json::array()}};
        return;
      case IntentKind::kCreateType: {
        json labels = json::array();
        for (const auto& l : in.body.value("labels", json::array())) labels.push_back(l);
        projected.objects[object_key] =
            json{{"exists", true}, {"kind", "type"},
                 {"type_kind", in.body.value("type_kind", "")},
                 {"enum_labels", labels}, {"depended_on_by", json::array()}};
        return;
      }
      case IntentKind::kAddEnumValue:
        if (projected.objects.contains(object_key)) {
          projected.objects[object_key]["enum_labels"].push_back(
              in.body.value("value", ""));
        }
        return;
      case IntentKind::kCreateFunction:
        projected.objects[object_key] =
            json{{"exists", true}, {"kind", "function"},
                 {"returns", in.body.value("returns", "")},
                 {"depended_on_by", json::array()}};
        return;
      case IntentKind::kCreateSequence:
        projected.objects[object_key] =
            json{{"exists", true}, {"kind", "sequence"},
                 {"depended_on_by", json::array()}};
        return;
      case IntentKind::kDropSchema:
      case IntentKind::kDropExtension:
      case IntentKind::kDropType:
      case IntentKind::kDropFunction:
      case IntentKind::kDropSequence:
        projected.objects[object_key] = json{{"exists", false}};
        (void)oq;
        return;
      // The mapping as the step leaves it, so that a second intent on the same
      // configuration is planned against it.
      case IntentKind::kSetTextSearchMapping: {
        // Not where the configuration is itself made by this specification:
        // nothing is known of its mapping, and nothing is compared with it.
        if (projected.objects.contains(object_key) &&
            projected.objects[object_key].value("mapping", json()).is_object()) {
          json resolved = json::array();
          for (const auto& d : in.body.value("dictionaries", json::array())) {
            const auto given = d.get<std::string>();
            for (const auto& known : projected.objects[object_key].value("dictionaries", json::array())) {
              const auto full = known.value("schema", "") + "." + known.value("name", "");
              if (full == given || (known.value("name", "") == given && known.value("visible", false))) {
                resolved.push_back(full);
                break;
              }
            }
          }
          for (const auto& tk : in.body.value("tokens", json::array())) {
            if (resolved.empty()) projected.objects[object_key]["mapping"].erase(tk.get<std::string>());
            else projected.objects[object_key]["mapping"][tk.get<std::string>()] = resolved;
          }
        }
        return;
      }
      default: return;
    }
  }
  const auto qualified = in.qualified_table();

  // A module kind that names no table -- a Citus node kind, which changes the
  // cluster rather than a relation -- projects too, into its module's own slot
  // like any other module projection. The tables guard below would return
  // before it for every one of them, and did: an intent registering the
  // coordinator and the next one setting its property were planned against
  // the cluster as it was, so the second refused a node the first had just
  // added. Core's rule -- order intents correctly and later ones see earlier
  // ones -- has to hold for module kinds as well.
  if (in.table().empty()) {
    switch (in.kind) {
#define PGLASWELL_PROJECT(enum_id, project_fn)                                 \
      case IntentKind::enum_id:                                                \
        static_assert(is_module_kind(IntentKind::enum_id),                     \
                      "a module may only project for kinds IT declared");      \
        project_fn(in, qualified, step,                                        \
                   projected.extensions[PGLASWELL_MODULE_SLOT]);               \
        return;
#include "modules/enabled_project.inc"
#undef PGLASWELL_PROJECT
      default: return;
    }
  }
  if (!projected.tables.contains(qualified)) return;

  switch (in.kind) {
// A module's kinds project too, or a later step in the SAME plan reads the
// database as it was rather than as the earlier step will have left it --
// which is how a function colocated with a table distributed two steps above
// would have been refused for colocating with something "not distributed".
//
// The arm calls a FUNCTION and hands it `projected.extensions[<its module>]`:
// its own subtree, and nothing else. This used to expand a raw block, which
// inherited this scope -- `projected`, `plan`, `out`, all of it -- so a module
// could have rewritten a core table's projection and changed how a core kind
// plans, which THE RULE (modules/README.md) forbids. An audit found it
// reachable; a function signature makes it unsayable.
//
// PGLASWELL_MODULE_SLOT comes from the generated include, not from the module,
// so the slot is not the module's to choose.
#define PGLASWELL_PROJECT(enum_id, project_fn)                                 \
    case IntentKind::enum_id:                                                  \
      static_assert(is_module_kind(IntentKind::enum_id),                       \
                    "a module may only project for kinds IT declared; "        \
                    "projecting for a core kind would change how a core kind " \
                    "plans");                                                  \
      project_fn(in, qualified, step,                                          \
                 projected.extensions[PGLASWELL_MODULE_SLOT]);                 \
      return;
#include "modules/enabled_project.inc"
#undef PGLASWELL_PROJECT
    case IntentKind::kAddColumn:
      projected.tables[qualified]["columns"][in.body.value("column", "")] =
          json{{"type", in.body.value("type", "")},
               {"not_null", !in.body.value("nullable", true)},
               {"projected_by_step", step.ordinal}};
      return;
    case IntentKind::kCreateIndex: {
      const auto keys = index_columns(in.body);
      bool has_expr = false;
      std::vector<std::string> cols;
      for (const auto& k : keys) {
        if (!k.expression.empty()) has_expr = true;
        cols.push_back(k.name);
      }
      // INCLUDE columns follow the key columns in the catalog's `columns`, so
      // the projection has to say the same -- key_column_count is what tells
      // the two apart, and a projection that omitted it would have a later step
      // read this index's payload as part of its key.
      const auto key_count = static_cast<int>(cols.size());
      for (const auto& c : in.body.value("include", json::array())) {
        cols.push_back(c.get<std::string>());
      }
      std::vector<std::string> opclasses;
      for (const auto& k : keys) opclasses.push_back(k.opclass);
      // The full column list and the predicate, not just the leading column.
      // unique_key_index() proves a key unique only from those two -- a
      // composite or partial unique index does not make its leading column
      // unique -- so a projection that carried the leading column alone would
      // make "create the unique index, then backfill on it" refuse the
      // backfill against a real database. The catalog reports both for a
      // real index; the projection has to say the same things about a
      // planned one.
      projected.tables[qualified]["indexes"][in.body.value("name", "")] =
          json{{"is_valid", true},
               {"is_unique", in.body.value("unique", false)},
               {"leading_column", cols.empty() ? "" : cols[0]},
               {"columns", cols},
               {"key_column_count", key_count},
               {"column_order", index_order_terms(keys)},
               {"column_opclasses", opclasses},
               {"method", in.body.value("method", "btree")},
               {"predicate", in.body.value("where", "")},
               {"options", index_options(in.body)},
               {"has_expressions", has_expr},
               {"definition", "(planned by step " + std::to_string(step.ordinal) + ")"},
               {"projected_by_step", step.ordinal}};
      return;
    }
    case IntentKind::kBackfill:
      return;  // changes rows, not structure
    case IntentKind::kDropIndex:
      projected.tables[qualified]["indexes"].erase(in.body.value("name", ""));
      return;
    case IntentKind::kSetNotNull: {
      const auto col = in.body.value("column", "");
      if (projected.tables[qualified]["columns"].contains(col)) {
        projected.tables[qualified]["columns"][col]["not_null"] = true;
      }
      return;
    }
    case IntentKind::kDropConstraint:
      projected.tables[qualified]["constraints"].erase(in.body.value("name", ""));
      return;
    case IntentKind::kAlterColumnType:
      projected.tables[qualified]["columns"][in.body.value("column", "")]["type"] =
          in.body.value("type", "");
      return;
    case IntentKind::kDropColumn:
      projected.tables[qualified]["columns"].erase(in.body.value("column", ""));
      return;
    case IntentKind::kCreateTable: {
      json cols = json::object();
      for (const auto& c : in.body.value("columns", json::array())) {
        cols[c.value("name", "")] =
            json{{"type", c.value("type", "")},
                 {"not_null", !c.value("nullable", true)}};
      }
      // A partition's columns are its parent's, and the parent learns of it.
      const auto parent = in.body.value("partition_of", "");
      if (!parent.empty() && projected.tables.contains(parent)) {
        cols = projected.tables[parent].value("columns", json::object());
        auto& pp = projected.tables[parent];
        if (!pp["partitions"].is_array()) pp["partitions"] = json::array();
        pp["partitions"].push_back(qualified);
        if (in.body.value("default", false)) {
          pp["default_partition"] = qualified;
          pp["default_partition_rows"] = 0;
        }
      }
      json entry{{"exists", true},
                 {"kind", in.body.contains("partition_by") ? "partitioned_table"
                                                           : "table"},
                 {"columns", cols},
                 {"indexes", json::object()}, {"constraints", json::object()},
                 {"dependent_views", json::object()},
                 {"referenced_by", json::array()}, {"size_estimate", 0}};
      if (in.body.contains("partition_by")) {
        entry["partition_by"] = in.body.value("partition_by", "");
        // What the catalog would say of it (PG_GET_PARTKEYDEF: "RANGE (at)"),
        // which is the same text in the same shape. Without it a parent made
        // earlier in the specification had no key anyone could read: an
        // attach planned a full scan under AccessExclusiveLock where a CHECK
        // on the bounds avoids it, and a unique index or constraint was
        // refused for a partition key that "is an expression".
        entry["partition_key"] = in.body.value("partition_by", "");
        entry["partitions"] = json::array();
        entry["partition_parts"] = json::array();
      }
      if (!parent.empty()) entry["is_partition"] = true;
      projected.tables[qualified] = entry;
      if (in.body.contains("primary_key")) {
        project_key_index(projected.tables[qualified], in.table() + "_pkey",
                          in.body["primary_key"], /*primary=*/true,
                          in.body.value("without_overlaps", false), step.ordinal);
      }
      return;
    }
    case IntentKind::kDropTable:
      projected.tables[qualified] = json{{"exists", false}};
      return;
    case IntentKind::kDeleteRows:
    case IntentKind::kInsertRows:
    case IntentKind::kUpdateRows:
    case IntentKind::kMergeRows:
    case IntentKind::kCopyRows:
      return;  // rows change, the schema does not
    case IntentKind::kSetRowSecurity:
      projected.tables[qualified]["row_security"] =
          json{{"enabled", in.body.value("enabled", false)},
               {"forced", in.body.value("force", false)}};
      return;
    case IntentKind::kCreatePolicy:
      projected.tables[qualified]["policies"][in.body.value("name", "")] =
          json{{"command", in.body.value("command", "ALL")}};
      return;
    case IntentKind::kDropPolicy:
      projected.tables[qualified]["policies"].erase(in.body.value("name", ""));
      return;
    case IntentKind::kSetTriggerState:
      projected.tables[qualified]["triggers"][in.body.value("trigger", "")]
               ["enabled"] = in.body.value("enabled", false);
      return;
    case IntentKind::kGrant:
    case IntentKind::kRevoke:
      return;  // privileges are not part of the shape later intents plan against
    case IntentKind::kCreateTrigger:
      projected.tables[qualified]["triggers"][in.body.value("name", "")] =
          json{{"enabled", true}};
      return;
    case IntentKind::kDropTrigger:
      projected.tables[qualified]["triggers"].erase(in.body.value("name", ""));
      return;
    case IntentKind::kDropView:
      projected.tables[qualified] = json{{"exists", false}};
      return;
    case IntentKind::kRenameTable: {
      const auto to = in.body.value("schema", "") + "." + in.body.value("to", "");
      projected.tables[to] = projected.tables[qualified];
      // The old name is FREE, which is something known, and not unknown, which
      // is what erasing it said. A table created under it later in the same
      // specification was planned and then not projected -- the guard above
      // returns for a name the projection does not hold -- so everything after
      // it was refused for a table that "does not exist". Reported from the
      // field: rename the table, create the partitioned parent under its old
      // name, give it keys and indexes, attach the renamed table -- one unit,
      // which had to be three specifications.
      projected.tables[qualified] = json{{"exists", false}};
      return;
    }
    case IntentKind::kRenameColumn: {
      auto& cols = projected.tables[qualified]["columns"];
      const auto from = in.body.value("column", "");
      if (cols.contains(from)) {
        cols[in.body.value("to", "")] = cols[from];
        cols.erase(from);
      }
      return;
    }
    case IntentKind::kRenameConstraint: {
      auto& cs = projected.tables[qualified]["constraints"];
      const auto from = in.body.value("name", "");
      if (cs.contains(from)) {
        cs[in.body.value("to", "")] = cs[from];
        cs.erase(from);
      }
      return;
    }
    // Handled above, before the tables guard: these are not relations, so
    // schema.table is not their key. Listed so -Werror=switch keeps proving the
    // set is complete.
    case IntentKind::kCreateSchema:
    case IntentKind::kDropSchema:
    case IntentKind::kCreateExtension:
    case IntentKind::kDropExtension:
    case IntentKind::kCreateType:
    case IntentKind::kDropType:
    case IntentKind::kAddEnumValue:
    case IntentKind::kCreateFunction:
    case IntentKind::kDropFunction:
    case IntentKind::kCreateSequence:
    case IntentKind::kDropSequence:
      return;
    case IntentKind::kDropNotNull:
      projected.tables[qualified]["columns"][in.body.value("column", "")]["not_null"] = false;
      return;
    case IntentKind::kCreateMaterializedView:
      projected.tables[in.body.value("schema", "") + "." + in.body.value("name", "")] =
          json{{"exists", true}, {"kind", "materialized_view"}};
      return;
    case IntentKind::kCreateTableAs:
      projected.tables[qualified] =
          json{{"exists", true}, {"kind", "table"}, {"columns", json::object()},
               {"indexes", json::object()}, {"constraints", json::object()}};
      return;
    case IntentKind::kCreatePublication:
    case IntentKind::kAlterPublication:
    case IntentKind::kDropPublication:
    case IntentKind::kCreateSubscription:
    case IntentKind::kAlterSubscription:
    case IntentKind::kDropSubscription:
    case IntentKind::kAlterObject:
    case IntentKind::kImportForeignSchema:
    case IntentKind::kSecurityLabel:
    case IntentKind::kAlterDefaultPrivileges:
    case IntentKind::kCreateObject:
    case IntentKind::kDropObject:
    case IntentKind::kCreateStatistics:
    case IntentKind::kDropStatistics:
    case IntentKind::kCreateRule:
    case IntentKind::kDropRule:
      return;
    case IntentKind::kSetIdentity:
    case IntentKind::kDropExpression:
    case IntentKind::kSetColumnOptions:
    case IntentKind::kSetTableOptions:
    case IntentKind::kSetLogged:
    case IntentKind::kSetTablespace:
    case IntentKind::kSetAccessMethod:
    case IntentKind::kSetReplicaIdentity:
    case IntentKind::kClusterOn:
    case IntentKind::kAlterColumnDefault:
    case IntentKind::kAlterSequence:
    case IntentKind::kAlterSchema:
    case IntentKind::kAlterExtension:
    case IntentKind::kAlterDomain:
    case IntentKind::kAlterFunction:
    case IntentKind::kAlterView:
    case IntentKind::kAlterPolicy:
    case IntentKind::kSetComment:
    case IntentKind::kSetOwner:
      return;
    case IntentKind::kAttachPartition: {
      const auto ch = in.body.value("schema", "") + "." + in.body.value("partition", "");
      projected.tables[qualified]["partitions"].push_back(ch);
      return;
    }
    case IntentKind::kDetachPartition: {
      const auto ch = in.body.value("schema", "") + "." + in.body.value("partition", "");
      auto& parts = projected.tables[qualified]["partitions"];
      for (auto it = parts.begin(); it != parts.end(); ++it) {
        if (it->get<std::string>() == ch) { parts.erase(it); break; }
      }
      return;
    }
    case IntentKind::kAddUniqueConstraint:
    case IntentKind::kAddPrimaryKey:
      projected.tables[qualified]["constraints"][in.body.value("name", "")] =
          json{{"type", in.kind == IntentKind::kAddPrimaryKey ? "p" : "u"},
               {"has_index", true},
               {"depended_on_by", json::array()}};
      for (const auto& c : in.body.value("columns", json::array())) {
        if (in.kind == IntentKind::kAddPrimaryKey) {
          projected.tables[qualified]["columns"][c.get<std::string>()]["not_null"] = true;
        }
      }
      project_key_index(projected.tables[qualified], in.body.value("name", ""),
                        in.body.value("columns", json::array()),
                        in.kind == IntentKind::kAddPrimaryKey,
                        in.body.value("without_overlaps", false), step.ordinal);
      return;
    case IntentKind::kReplaceView: {
      const auto v = in.body.value("schema", "") + "." + in.body.value("name", "");
      projected.tables[v]["exists"] = true;
      if (!projected.tables[v].contains("kind")) projected.tables[v]["kind"] = "view";
      projected.tables[v]["view_definition"] = in.body.value("definition", "");
      return;
    }
    case IntentKind::kAddExclusionConstraint:
      projected.tables[qualified]["constraints"][in.body.value("name", "")] =
          json{{"type", "x"}, {"has_index", true}, {"depended_on_by", json::array()}};
      return;
    case IntentKind::kSetTextSearchMapping:
      return;   // an object, projected above
    case IntentKind::kAddForeignKey:
    case IntentKind::kAddCheckConstraint:
      // A constraint, not a relation or a column: nothing a later intent in
      // this spec reads through Observations changes.
      return;
  }
}

namespace detail {
// EVERY step that asks for a lock the application queues behind, on a table
// that is already there, takes the weaker lock first and is marked for the
// executor's short-timeout retry (weaker_lock_first, above).
//
// The recipes had it where a field report found the queue: set_not_null, the
// NOT VALID adds, the fill recipe. The same request is made by a plain ADD
// COLUMN, a DROP COLUMN, a rename, a trigger, a policy -- an audit counted
// some thirty kinds -- and behind an autovacuum or one long transaction each
// of them stops the application for all of lock_timeout in the same way. So
// it is done here, once, for whatever a kind's planner emitted, rather than
// remembered at thirty sites.
//
// Not a scan (VALIDATE takes only the weaker lock anyway), not a step outside
// a transaction, not one that already has it, and not a statement on an index
// alone. Only an ordinary or partitioned table can be named in LOCK TABLE.
inline void take_weaker_lock_first(const Intent& in, const Observations& obs,
                                   std::vector<Step>& steps) {
  std::vector<std::string> tables;
  switch (in.kind) {
    case IntentKind::kAddColumn:
    case IntentKind::kDropColumn:
    case IntentKind::kAlterColumnType:
    case IntentKind::kDropConstraint:
    case IntentKind::kRenameTable:
    case IntentKind::kRenameColumn:
    case IntentKind::kRenameConstraint:
    case IntentKind::kDropTable:
    case IntentKind::kCreateTrigger:
    case IntentKind::kDropTrigger:
    case IntentKind::kSetTriggerState:
    case IntentKind::kSetRowSecurity:
    case IntentKind::kCreatePolicy:
    case IntentKind::kAlterPolicy:
    case IntentKind::kDropPolicy:
    case IntentKind::kAlterColumnDefault:
    case IntentKind::kDropNotNull:
    case IntentKind::kSetIdentity:
    case IntentKind::kDropExpression:
    case IntentKind::kSetColumnOptions:
    case IntentKind::kSetLogged:
    case IntentKind::kSetTablespace:
    case IntentKind::kSetAccessMethod:
    case IntentKind::kSetReplicaIdentity:
    case IntentKind::kCreateRule:
    case IntentKind::kDropRule:
    case IntentKind::kSetOwner:
    case IntentKind::kAddPrimaryKey:
    case IntentKind::kAddUniqueConstraint:
    case IntentKind::kAddExclusionConstraint:
    case IntentKind::kAddCheckConstraint:
    case IntentKind::kAddForeignKey:
    case IntentKind::kSetNotNull:
    case IntentKind::kCreateIndex:
    case IntentKind::kDropIndex:
      tables.push_back(in.qualified_table());
      break;
    case IntentKind::kAttachPartition:
      tables.push_back(in.body.value("schema", "") + "." + in.body.value("partition", ""));
      break;
    case IntentKind::kDetachPartition:
      tables.push_back(in.qualified_table());
      tables.push_back(in.body.value("schema", "") + "." + in.body.value("partition", ""));
      break;
    case IntentKind::kCreateTable:
      if (in.body.contains("partition_of") && in.body["partition_of"].is_string()) {
        tables.push_back(in.body["partition_of"].get<std::string>());
      }
      break;
    default:
      return;
  }
  std::vector<std::string> lockable;
  for (const auto& q : tables) {
    const auto& t = obs.table(q);
    const auto kind = t.value("kind", "");
    if (t.value("exists", false) && (kind == "table" || kind == "partitioned_table")) {
      lockable.push_back(quote_qualified(q));
    }
  }
  if (lockable.empty()) return;
  for (auto& step : steps) {
    if (step.action != Action::kApply || step.sql.empty()) continue;
    if (step.txn_class != TxnClass::kRequired && step.txn_class != TxnClass::kOptional) continue;
    if (step.detail.value("exclusive_retry", false)) continue;
    // Only a lock that readers or writers wait behind.
    if (step.lock.find("AccessExclusiveLock") == std::string::npos &&
        step.lock.find("ShareRowExclusiveLock") == std::string::npos &&
        step.lock.find("ShareLock") == std::string::npos) {
      continue;
    }
    bool skip = false;
    for (const auto& q : step.sql) {
      if (q.find("VALIDATE CONSTRAINT") != std::string::npos) skip = true;
    }
    if (step.sql.front().rfind("ALTER INDEX ", 0) == 0) skip = true;
    if (skip) continue;
    weaker_lock_first(step, lockable);
  }
}
}  // namespace detail

namespace detail {
// "schema"."name" at `at`, or "" when what is there is not that.
inline std::string quoted_relation_at(const std::string& s, std::size_t at) {
  std::size_t i = at;
  for (int part = 0; part < 2; ++part) {
    if (i >= s.size() || s[i] != '"') return {};
    ++i;
    while (i < s.size()) {
      if (s[i] == '"') {
        if (i + 1 < s.size() && s[i + 1] == '"') { i += 2; continue; }
        break;
      }
      ++i;
    }
    if (i >= s.size()) return {};
    ++i;
    if (part == 0) {
      if (i >= s.size() || s[i] != '.') return {};
      ++i;
    }
  }
  return s.substr(at, i - at);
}

// A statement the dry run leaves to the job because it reads or builds over
// the whole table is, for the same reason, one whose length is the table's and
// not the tool's to cap: statement_timeout_ms (two minutes by default) exists
// for the short statements, and cancelled a key with a period on 69.5 million
// rows at exactly two minutes, in the job, after a plan that had said how much
// there was to index (2026-10-08). CREATE INDEX CONCURRENTLY has always run
// without it (executor.h, run_nontransactional); this is the same decision for
// a statement that has to be inside a transaction. Not for a step that is
// cheap because a scan before it proved the rows: that one is short.
inline void lift_statement_timeout(std::vector<Step>& steps) {
  for (auto& step : steps) {
    if (step.action != Action::kApply) continue;
    if (step.txn_class == TxnClass::kForbidden) continue;
    if (!step.detail.contains("not_rehearsed")) continue;
    if (step.detail.value("not_rehearsed", "") == kNeedsTheScan) continue;
    step.detail["no_statement_timeout"] = true;
  }
}

// For whatever a kind's planner emitted: every index build and constraint
// build the dry run will not run gets its definition checked on an empty copy
// of the table it names (check_on_empty_copy, planner_base.h). Done here once,
// for the same reason the weaker lock is: the builds are emitted at a dozen
// sites, plain, per partition and per part.
inline void check_definitions_on_empty_copy(const Intent& in, std::vector<Step>& steps) {
  switch (in.kind) {
    case IntentKind::kCreateIndex:
    case IntentKind::kAddUniqueConstraint:
    case IntentKind::kAddPrimaryKey:
    case IntentKind::kAddExclusionConstraint:
      break;
    default:
      return;
  }
  for (auto& step : steps) {
    if (step.action != Action::kApply || step.detail.contains("rehearse_on_copy")) continue;
    const bool left_out = step.txn_class == TxnClass::kForbidden ||
                          (step.detail.contains("not_rehearsed") &&
                           step.detail.value("not_rehearsed_leaves_gap", false));
    if (!left_out) continue;
    for (const auto& stmt : step.sql) {
      std::size_t target = std::string::npos;
      std::string on_copy = stmt;
      if (stmt.rfind("CREATE INDEX ", 0) == 0 || stmt.rfind("CREATE UNIQUE INDEX ", 0) == 0) {
        const auto conc = on_copy.find(" CONCURRENTLY ");
        if (conc != std::string::npos && conc < on_copy.find(" ON ")) {
          on_copy.erase(conc, std::string(" CONCURRENTLY").size());
        }
        const auto on = on_copy.find(" ON ");
        if (on == std::string::npos) continue;
        target = on + 4;
        if (on_copy.compare(target, 5, "ONLY ") == 0) target += 5;
      } else if (stmt.rfind("ALTER TABLE ", 0) == 0 &&
                 stmt.find(" ADD CONSTRAINT ") != std::string::npos &&
                 stmt.find(" USING INDEX ") == std::string::npos) {
        target = std::string("ALTER TABLE ").size();
        if (on_copy.compare(target, 5, "ONLY ") == 0) target += 5;
      } else {
        continue;
      }
      const auto rel = quoted_relation_at(on_copy, target);
      if (rel.empty()) continue;
      on_copy.replace(target, rel.size(), kEmptyCopy);
      check_on_empty_copy(step, rel, on_copy);
    }
  }
}
}  // namespace detail

// Every enabled module's answer to: how may an index be built and dropped on
// this table? (planner_base.h, IndexTraits). EVERY module is asked and the
// answers are merged, because they answer different questions: how to build,
// how much data, how much memory. The first to answer used to win, and on a
// hypertable with a vector column that was whichever the build listed first --
// pgvector's memory request hid TimescaleDB's "no concurrent build", or
// TimescaleDB's answer hid the memory request.
//
//   concurrent      false if any module says so: the restriction is real
//                   whoever else has no objection.
//   size, rows      the largest reported; a module reports them only for a
//                   table whose own relation does not hold the rows.
//   per-part option, parts, scope    the first given.
//   memory          the largest asked for, by total or by row times `rows`.
//
// `decided_by` names the module that decided the BUILD: the one that ruled out
// a concurrent build, else the first to give a size, parts or an option, else
// the first that answered at all. `memory_by` in the result names the one that
// asked for memory.
#include "modules/enabled_index_headers.h"
// `in` is the intent being planned, read-only, so a module can say how much
// memory THIS index would like (an HNSW graph depends on its columns and m).
inline IndexTraits index_traits(const Observations& obs, const std::string& qualified,
                                const Intent& in, std::string& decided_by) {
  IndexTraits merged;
  std::string first, first_build, not_concurrent, per_row_by;
#define PGLASWELL_INDEX_TRAITS(module_name, traits_fn)                              \
  {                                                                                  \
    auto t = traits_fn(obs, qualified, in);                                          \
    if (t.answered) {                                                                \
      if (first.empty()) first = module_name;                                        \
      merged.answered = true;                                                        \
      if (!t.concurrent) {                                                           \
        merged.concurrent = false;                                                   \
        if (not_concurrent.empty()) not_concurrent = module_name;                    \
      }                                                                              \
      if (first_build.empty() &&                                                     \
          (t.size_bytes >= 0 || !t.parts.empty() || !t.per_part_option.empty())) {   \
        first_build = module_name;                                                   \
      }                                                                              \
      if (merged.per_part_option.empty() && !t.per_part_option.empty()) {            \
        merged.per_part_option = t.per_part_option;                                  \
        merged.per_part_unique = t.per_part_unique;                                  \
      }                                                                              \
      if (t.size_bytes > merged.size_bytes) merged.size_bytes = t.size_bytes;        \
      if (t.rows > merged.rows) merged.rows = t.rows;                                \
      if (merged.scope.empty()) merged.scope = t.scope;                              \
      if (merged.parts.empty()) merged.parts = std::move(t.parts);                   \
      if (t.memory_wanted > merged.memory_wanted) {                                  \
        merged.memory_wanted = t.memory_wanted;                                      \
        merged.memory_by = module_name;                                              \
      }                                                                              \
      if (t.memory_per_row > merged.memory_per_row) {                                \
        merged.memory_per_row = t.memory_per_row;                                    \
        per_row_by = module_name;                                                    \
      }                                                                              \
    }                                                                                \
  }
#include "modules/enabled_index_traits.h"
#undef PGLASWELL_INDEX_TRAITS
  (void)obs;
  (void)qualified;
  (void)in;
  // A module that knows what a row costs, on a table whose rows another counts.
  if (merged.memory_per_row > 0 && merged.rows > 0 &&
      merged.rows * merged.memory_per_row > merged.memory_wanted) {
    merged.memory_wanted = merged.rows * merged.memory_per_row;
    merged.memory_by = per_row_by;
  }
  decided_by = !not_concurrent.empty() ? not_concurrent
               : !first_build.empty()  ? first_build
                                       : first;
  return merged;
}

// Every enabled module's answer to: can a constraint on this table be
// validated in a step of its own? (planner_base.h, ConstraintTraits). The
// first module to answer wins; `decided_by` names it.
#include "modules/enabled_constraint_headers.h"
inline ConstraintTraits constraint_traits(const Observations& obs, const std::string& qualified,
                                          std::string& decided_by) {
#define PGLASWELL_CONSTRAINT_TRAITS(module_name, traits_fn) \
  {                                                          \
    auto t = traits_fn(obs, qualified);                      \
    if (t.answered) {                                        \
      decided_by = module_name;                              \
      return t;                                              \
    }                                                        \
  }
#include "modules/enabled_constraint_traits.h"
#undef PGLASWELL_CONSTRAINT_TRAITS
  (void)obs;
  (void)qualified;
  decided_by.clear();
  return {};
}

// Where VALIDATE CONSTRAINT is not available, the statement that adds the
// constraint validates it too, and its lock is held for the scan. This fills
// in what every such step says: who decided, over how much data, and the
// warning that the lock is not the brief one the two-step recipe would take.
inline void validate_in_one_step(Step& step, Plan& plan, const ConstraintTraits& traits,
                                 const std::string& by, const std::string& qualified,
                                 const std::string& what, const std::string& lock,
                                 const std::string& blocks) {
  const std::string scope = traits.scope.empty() ? qualified : traits.scope;
  const std::string over =
      traits.size_bytes >= 0 ? ", over " + detail::human_bytes(traits.size_bytes) : "";
  step.txn_class = TxnClass::kRequired;
  step.own_transaction = true;
  step.lock = lock + " on " + scope + ", held for the whole scan";
  step.why = by + " refuses VALIDATE CONSTRAINT on " + qualified + " (\"" + traits.reason +
             "\"), so NOT VALID followed by VALIDATE would commit the first step and "
             "fail on the second -> validated by the statement that adds it" + over;
  step.detail["validated_in_one_step_by"] = by;
  if (traits.rows >= 0) step.detail["rows"] = traits.rows;
  // The statement IS the scan, under its own lock: not for the dry run.
  do_not_rehearse(step, detail::kHeavyNotRehearsed, /*leaves_gap=*/true);
  plan.warnings.push_back(
      what + " on " + qualified + " is validated in one statement: " + by +
      " allows no separate VALIDATE CONSTRAINT here. " + blocks + " " + scope +
      " block for the whole scan" + over + ". Schedule it for a quiet window.");
}

// The per-part option as SQL: "name" or "namespace.name", unquoted because a
// namespaced reloption is two labels, and validated here because it reaches
// SQL. A module handing anything else is a bug; the build is refused loudly
// rather than emitting it.
inline std::string per_part_option_sql(const std::string& option) {
  // One or two labels of [a-z_][a-z0-9_]*, joined by a dot. Written out rather
  // than as a std::regex: GCC 14 raises a false -Wmaybe-uninitialized inside
  // libstdc++'s <regex> in an optimised sanitizer build, and -Werror makes that
  // a build failure.
  const auto label = [](const std::string& l) {
    if (l.empty() || !(std::islower(static_cast<unsigned char>(l[0])) || l[0] == '_')) return false;
    return std::all_of(l.begin(), l.end(), [](char c) {
      return std::islower(static_cast<unsigned char>(c)) ||
             std::isdigit(static_cast<unsigned char>(c)) || c == '_';
    });
  };
  const auto dot = option.find('.');
  const bool ok = dot == std::string::npos
                      ? label(option)
                      : label(option.substr(0, dot)) && label(option.substr(dot + 1));
  if (!ok) {
    throw std::logic_error("a module answered with an index option that is not a "
                           "(namespaced) identifier: " + option);
  }
  return option;
}

// The name of the index on one part: <part>_<index>, as TimescaleDB names the
// ones it makes itself. Empty when it would not fit an identifier.
inline std::string index_part_name(const IndexPart& part, const std::string& name) {
  const auto bare = part.relation.substr(part.relation.find('.') + 1);
  const auto child = bare + "_" + name;
  return child.size() > 63 ? std::string() : child;
}

// How many parts still lack a valid index of this name; -1 when a name would
// not fit, in which case this recipe is not used at all.
inline int index_parts_missing(const IndexTraits& traits, const std::string& name) {
  int missing = 0;
  for (const auto& part : traits.parts) {
    const auto child = index_part_name(part, name);
    if (child.empty()) return -1;
    const auto it = part.indexes.find(child);
    if (it == part.indexes.end() || !it->second) ++missing;
  }
  return missing;
}

// An index built on each part CONCURRENTLY, after an index ON ONLY the parent
// (IndexTraits::parts). The parent first: it is a catalog change, and from
// then on a part created while the rest are being built gets its index by
// itself. Then each existing part, which blocks no write. A module said this
// is possible here and what the parts are; every statement is core's.
//
// Resumable from the reading: a part that has its index, valid, is left
// alone, and one whose concurrent build failed has the invalid index dropped
// first. Each concurrent build gets its own validity check, as any does.
namespace detail {
// A build that says how much memory it wants (an HNSW graph, from pgvector)
// is raised toward it when no ceiling is configured -- the configured case
// is applied to every index step, and wins. The limit is deduced from
// shared_buffers (index_build_mwm_bytes), so the raise is bounded by the one
// memory figure every server is tuned by.
inline void raise_build_memory(Step& step, const IndexTraits& traits,
                               const Observations& obs, const ExecutorConfig& cfg) {
  if (!traits.answered || traits.memory_wanted <= 0 || cfg.maintenance_work_mem_mb != 0) return;
  const auto budget = detail::compute_budget(obs, cfg);
  const long long server = budget["maintenanceWorkMem"].value("serverDefaultKb", 0LL) * 1024;
  const long long eff = index_build_mwm_bytes(budget, traits.memory_wanted);
  if (eff <= server) return;
  const long long mb = (eff + (1LL << 20) - 1) >> 20;
  step.detail["maintenance_work_mem_mb"] = mb;
  step.detail["memory_wanted_by"] = traits.memory_by;
  step.why += "; maintenance_work_mem raised to " + std::to_string(mb) +
              "MB for this build: " + traits.memory_by + " says it needs about " +
              detail::human_bytes(traits.memory_wanted) +
              (eff < traits.memory_wanted
                   ? ", limited to " +
                         budget["maintenanceWorkMem"].value("derivedFrom", std::string())
                   : std::string()) +
              " (no maintenance_work_mem_mb configured)";
}
}  // namespace detail

inline void plan_index_by_parts(const Intent& in, const IndexTraits& traits,
                                const std::string& by, const std::string& using_tail,
                                bool parent_exists, Plan& plan, std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto name = in.body.value("name", "");
  const std::string scope = traits.scope.empty() ? qualified : traits.scope;
  const std::string size =
      traits.size_bytes >= 0 ? "size " + detail::human_bytes(traits.size_bytes) + ", and " : "";

  if (!parent_exists) {
    Step parent;
    parent.kind = in.kind_name;
    parent.txn_class = TxnClass::kRequired;
    parent.own_transaction = true;
    parent.lock = "ShareLock on " + scope + ", briefly: a catalog change, no part is read";
    parent.sql.push_back("CREATE INDEX " + detail::quote_identifier(name) + " ON ONLY " +
                         sql_rel + using_tail + ";");
    parent.sql.push_back("COMMENT ON INDEX " + detail::quote_identifier(in.schema()) + "." +
                         detail::quote_identifier(name) + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
    parent.why = size + by + " says a concurrent build is not possible on " + qualified +
                 " itself but is on each of its parts -> the index is created on the "
                 "parent ONLY, which reads nothing, and each part is then built "
                 "concurrently. A part created from here on gets its index by itself";
    parent.detail["index"] = name;
    parent.detail["schema"] = in.schema();
    parent.detail["index_build_by"] = by;
    if (traits.rows >= 0) parent.detail["rows"] = traits.rows;
    weaker_lock_first(parent, {sql_rel});
    out.push_back(std::move(parent));
  }

  int position = 0, built = 0;
  for (const auto& part : traits.parts) {
    ++position;
    const auto child = index_part_name(part, name);
    const auto have = part.indexes.find(child);
    if (have != part.indexes.end() && have->second) continue;  // already there, valid
    const auto part_schema = part.relation.substr(0, part.relation.find('.'));
    const auto sql_child = detail::quote_identifier(part_schema) + "." +
                           detail::quote_identifier(child);
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kForbidden;
    s.own_transaction = true;
    s.lock = "ShareUpdateExclusiveLock on " + part.relation + " -- blocks neither reads nor writes";
    if (have != part.indexes.end()) {
      // A concurrent build that failed leaves an invalid index of this name.
      s.sql.push_back("DROP INDEX CONCURRENTLY " + sql_child + ";");
      s.detail["recovering_invalid_index"] = true;
    }
    s.sql.push_back("CREATE INDEX CONCURRENTLY " + detail::quote_identifier(child) + " ON " +
                    detail::quote_qualified(part.relation) + using_tail + ";");
    s.why = "part " + std::to_string(position) + " of " + std::to_string(traits.parts.size()) +
            ": built concurrently on the part itself, so a write that touches every "
            "part is not held behind it";
    s.detail["partition"] = part.relation;
    s.detail["index"] = child;
    s.detail["schema"] = part_schema;
    s.detail["must_verify_valid"] = true;
    s.detail["failure_mode"] =
        "a failed CREATE INDEX CONCURRENTLY leaves an INVALID index on this part; "
        "the next step reads indisvalid, and a re-plan drops it and builds this "
        "part again, leaving the parts already done alone";
    out.push_back(std::move(s));
    ++built;
  }
  if (parent_exists && built == 0) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kSatisfied;
    s.why = "index already present, and valid on every part";
    out.push_back(std::move(s));
    return;
  }
  plan.warnings.push_back(
      "\"" + name + "\" on " + qualified + " is built part by part: " +
      std::to_string(built) + " of " + std::to_string(traits.parts.size()) +
      " part(s) concurrently, each in a step of its own with its own validity "
      "check" + (parent_exists ? ", continuing an earlier attempt" : "") + ". " + by +
      " counts an index of the same definition on a part as the parent index's -- "
      "that is what was measured, not something its documentation promises -- so "
      "the last step of each part is the proof that it is there and valid. If the "
      "job stops partway the index exists on some parts only; applying the "
      "specification again builds the rest.");
}

// What a create_index intent asks for, in the terms an existing index is read
// in: one description, used wherever "is that index the one this asks for?" is
// decided -- on a table, and on each partition of a partitioned one.
struct IndexWanted {
  std::string method;
  bool unique = false;
  std::vector<std::string> columns;   // key columns; "" for an expression
  std::vector<std::string> include;
  std::vector<std::string> order;
  std::vector<std::string> opclasses;
  std::vector<std::string> options;
  std::string predicate;              // normalised
  bool has_expression_key = false;
};

inline std::string normalize_index_predicate(const std::string& p) {
    std::string norm;
    bool in_string = false;
    for (std::size_t i = 0; i < p.size(); ++i) {
      const char c = p[i];
      if (c == '\'') {
        in_string = !in_string;
        norm += c;
        continue;
      }
      if (in_string) {  // never touch the inside of a literal
        norm += c;
        continue;
      }
      if (c == ':' && i + 1 < p.size() && p[i + 1] == ':') {
        // Skip ::identifier, and an optional (n) or [] suffix.
        i += 2;
        while (i < p.size() && (std::isalnum(static_cast<unsigned char>(p[i])) ||
                                p[i] == '_' || p[i] == '.')) {
          ++i;
        }
        if (i < p.size() && p[i] == '(') {
          while (i < p.size() && p[i] != ')') ++i;
        } else if (i + 1 < p.size() && p[i] == '[' && p[i + 1] == ']') {
          ++i;
        } else {
          --i;
        }
        continue;
      }
      if (c == ' ' || c == '\n' || c == '\t') {
        if (!norm.empty() && norm.back() != ' ') norm += ' ';
        continue;
      }
      norm += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    // Strip balanced outer parentheses.
    auto trim = [](std::string v) {
      while (!v.empty() && v.front() == ' ') v.erase(v.begin());
      while (!v.empty() && v.back() == ' ') v.pop_back();
      return v;
    };
    norm = trim(norm);
    while (norm.size() > 1 && norm.front() == '(' && norm.back() == ')') {
      int depth = 0;
      bool wraps = true;
      for (std::size_t i = 0; i < norm.size(); ++i) {
        if (norm[i] == '(') ++depth;
        if (norm[i] == ')') --depth;
        if (depth == 0 && i + 1 < norm.size()) { wraps = false; break; }
      }
      if (!wraps) break;
      norm = trim(norm.substr(1, norm.size() - 2));
    }
    return norm;
}

inline IndexWanted index_wanted(const json& body) {
  IndexWanted w;
  w.method = body.value("method", "btree");
  w.unique = body.value("unique", false);
  const auto keys = index_columns(body);
  for (const auto& k : keys) {
    w.columns.push_back(k.name);
    w.opclasses.push_back(k.opclass);
    if (!k.expression.empty()) w.has_expression_key = true;
  }
  for (const auto& c : body.value("include", json::array())) {
    w.include.push_back(c.get<std::string>());
  }
  w.order = index_order_terms(keys);
  w.options = index_options(body);
  w.predicate = normalize_index_predicate(body.value("where", ""));
  return w;
}

// An existing index against the one asked for. `considered` is false where
// nothing can be said at all: the index is invalid, is over expressions, the
// intent is, or the access method differs. Otherwise each part of the answer
// is here separately, because the plain path warns on some combinations
// (a reversed order, other storage parameters, predicates that differ as
// written) and both paths conclude "the same index" only from all of them.
struct IndexComparison {
  bool considered = false;
  bool comparable = false;
  bool same_columns = false;
  bool same_include = false;
  bool same_opclasses = false;
  bool same_order = false;
  bool same_options = false;
  bool same_unique = false;
  std::string predicate;              // the existing index's, normalised
  std::vector<std::string> columns;   // its key columns
  std::vector<std::string> order;
  bool same_shape() const {
    return comparable && same_columns && same_include && same_opclasses && same_order &&
           same_options && same_unique;
  }
  bool identical(const IndexWanted& w) const {
    return considered && same_shape() && predicate == w.predicate;
  }
};

inline IndexComparison compare_index(const json& ex, const IndexWanted& w) {
  IndexComparison c;
  if (!ex.value("is_valid", false)) return c;
  // An index over expressions cannot be compared by column name, and a
  // partial comparison would be worse than none. That cuts both ways: if
  // THIS spec indexes an expression, there is equally nothing to compare.
  if (ex.value("has_expressions", false)) return c;
  if (w.has_expression_key) return c;
  if (ex.value("method", "") != w.method) return c;
  c.considered = true;

  // Key columns only. The catalog lists INCLUDE payload in `columns` too,
  // and payload neither orders nor restricts anything -- so an index keyed
  // the same with different payload is a DIFFERENT index, and comparing the
  // concatenation would have called them equal.
  for (const auto& col : ex.value("columns", json::array())) {
    c.columns.push_back(col.get<std::string>());
  }
  const auto key_count = static_cast<std::size_t>(
      ex.value("key_column_count", static_cast<int>(c.columns.size())));
  std::vector<std::string> ex_include;
  if (key_count < c.columns.size()) {
    ex_include.assign(c.columns.begin() + static_cast<long>(key_count), c.columns.end());
    c.columns.resize(key_count);
  }
  for (const auto& o : ex.value("column_order", json::array())) {
    c.order.push_back(o.get<std::string>());
  }
  std::vector<std::string> ex_opclasses;
  for (const auto& o : ex.value("column_opclasses", json::array())) {
    ex_opclasses.push_back(o.get<std::string>());
  }
  c.predicate = normalize_index_predicate(ex.value("predicate", ""));
  // Same columns is no longer enough to call two indexes the same. An
  // operator class changes which operators the index can answer at all, and
  // a direction changes which orderings it serves -- so an index differing
  // in either is a different index, and adopting or renaming it would leave
  // the database without what the spec asked for while reporting success.
  //
  // A reading that does not carry column_order or column_opclasses cannot
  // support the EQUIVALENCE conclusion -- rather than assume they match, a
  // missing reading is not a matching one. It does not block the weaker
  // prefix-redundancy warning, which is a claim about column names only and
  // is true whatever the ordering.
  c.comparable = c.order.size() == c.columns.size() &&
                 ex_opclasses.size() == c.columns.size();
  c.same_columns = c.columns == w.columns;
  c.same_include = ex_include == w.include;
  c.same_opclasses = c.comparable && ex_opclasses == w.opclasses;
  c.same_order = c.comparable && c.order == w.order;
  // Storage parameters are part of what was asked for: an HNSW index with
  // m = 16 and one with m = 32 answer the same queries at different recall
  // and size. The catalog always reports `options`; a reading without it (a
  // hand-written one) means none.
  c.same_options = catalog_index_options(ex) == w.options;
  c.same_unique = ex.value("is_unique", false) == w.unique;
  return c;
}

inline void plan_create_index(const Intent& in, const Observations& obs,
                              const ExecutorConfig& cfg, Plan& plan,
                              std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  // Suppressible, because this rule can hand off: a partitioned parent needs a
  // whole recipe rather than one step, and the handler emits its own. Without
  // the flag the guard would also push this now-unused stub, and the plan
  // would carry a step that does nothing.
  bool handed_off = false;
  struct Emit {
    std::vector<Step>& o; Step& s; const bool& skip;
    ~Emit() { if (!skip) o.push_back(s); }
  } emit{out, step, handed_off};
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto name = in.body.value("name", "");
  const bool unique = in.body.value("unique", false);
  const auto method = in.body.value("method", "btree");
  const auto where = in.body.value("where", "");

  const auto keys = index_columns(in.body);
  std::vector<std::string> include_columns;
  for (const auto& c : in.body.value("include", json::array())) {
    include_columns.push_back(c.get<std::string>());
  }

  // Two lists, deliberately. `columns` is compared against the catalog's own
  // column names -- which arrive unquoted -- so quoting it in place would make
  // every equivalence check compare unequal things, which is the very failure
  // require_identifier's comment warns about. `quoted_columns` is the one that
  // reaches SQL.
  //
  // An expression key contributes an EMPTY name rather than being dropped: the
  // equivalence check declines to compare an index with expressions at all, and
  // a list that silently skipped them would compare a three-column index as
  // though it had two.
  std::vector<std::string> columns;
  for (const auto& k : keys) columns.push_back(k.name);
  std::vector<std::string> quoted_columns;
  for (const auto& k : keys) quoted_columns.push_back(index_column_sql(k));
  // Everything after the relation, for a recipe that names more than one
  // (plan_index_by_parts): the same text for the parent and for each part.
  std::string using_tail;
  {
    std::string include;
    if (!include_columns.empty()) {
      std::vector<std::string> q;
      for (const auto& c : include_columns) q.push_back(detail::quote_identifier(c));
      include = " INCLUDE (" + detail::join(q, ", ") + ")";
    }
    using_tail = " USING " + method + " (" + detail::join(quoted_columns, ", ") + ")" +
                 include + index_with_sql(in.body) + (where.empty() ? "" : " WHERE " + where);
  }
  const auto want_order = index_order_terms(keys);

  if (!t.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = qualified + " does not exist";
    plan.conflicts.push_back(step.why);
    return;
  }

  const json indexes = t.value("indexes", json::object());
  bool rebuild_after_drop = false;
  if (indexes.contains(name)) {
    const auto& existing = indexes[name];
    // S5, measured 2026-09-05: a failed CREATE INDEX CONCURRENTLY leaves an
    // index that appears in pg_indexes like any other, with indisvalid=false.
    // An idempotence check that asked "does an index of this name exist?"
    // would answer yes and skip the rebuild forever. indisvalid must be read.
    if (!existing.value("is_valid", false)) {
      rebuild_after_drop = true;
    } else {
      // Present and valid on the table -- but where the index is built part
      // by part, the parent's is a catalog entry, and "done" means every part
      // has its own. An attempt that stopped partway is continued here.
      {
        std::string parts_by;
        const auto parts_traits = index_traits(obs, qualified, in, parts_by);
        if (!parts_traits.parts.empty() && !unique &&
            index_parts_missing(parts_traits, name) > 0) {
          handed_off = true;
          plan_index_by_parts(in, parts_traits, parts_by, using_tail,
                              /*parent_exists=*/true, plan, out);
          return;
        }
      }
      step.action = Action::kSatisfied;
      step.why = "index already present and valid";
      step.detail["existing_definition"] = existing.value("definition", "");
      // Present under the declared name but built with other storage
      // parameters: satisfied, because the name is the identity -- and said,
      // because an HNSW index built with the default m is not the one a spec
      // asking for m = 32 describes. Changing them is a rebuild, which is a
      // decision for the author, not something to do on a re-run.
      if (in.body.contains("with") && existing.contains("options") &&
          catalog_index_options(existing) != index_options(in.body)) {
        plan.warnings.push_back(
            "the index " + name + " on " + qualified + " exists with storage "
            "parameters [" + detail::join(catalog_index_options(existing), ", ") +
            "], not the [" + detail::join(index_options(in.body), ", ") +
            "] this specification asks for. It is left as it is: changing them "
            "means rebuilding it, so drop it and create it again in a later "
            "specification if they matter.");
      }
      return;
    }
  }

  // An index identical to one already present, under a different name, is a
  // permanent cost paid on every write forever. The name check above does not
  // catch it, because the name is the one thing that differs.
  //
  // Identical is a CONFLICT: there is no reading of the database that makes
  // building it correct. Prefix-redundancy is a WARNING, because there are
  // legitimate reasons to want a narrower index -- a smaller one, a different
  // fillfactor -- and refusing would be this tool overriding a judgement it is
  // not equipped to make.
  {
    // PostgreSQL renders a predicate its own way: a spec's
    //   status = 'open'
    // comes back from pg_get_expr as
    //   (status = 'open'::text)
    // so a raw string comparison never matches. Measured on 18.6.
    //
    // This normalises the common shapes -- outer parens, ::type casts,
    // whitespace, case -- and NOTHING MORE. Two SQL expressions being
    // equivalent is not decidable by string munging, so a match here upgrades
    // to a conflict and a mismatch only warns. Claiming a duplicate on the
    // strength of a normaliser would be exactly the confidently-wrong answer
    // this tool must not give.
    const auto wanted = index_wanted(in.body);
    const auto& want_pred = wanted.predicate;
    for (auto it = indexes.begin(); it != indexes.end(); ++it) {
      if (it.key() == name) continue;
      const auto& ex = it.value();
      // One comparison, shared with the partitioned recipe (compare_index).
      const auto cmp = compare_index(ex, wanted);
      if (!cmp.considered) continue;
      const auto& ex_cols = cmp.columns;
      const auto& ex_order = cmp.order;
      const auto& ex_pred = cmp.predicate;
      const bool comparable = cmp.comparable;
      const bool same_columns = cmp.same_columns;
      const bool same_include = cmp.same_include;
      const bool same_opclasses = cmp.same_opclasses;
      const bool same_order = cmp.same_order;

      // A btree reads backwards as a whole, so an index whose every key column
      // is flipped answers this one's ordering at the same cost. Worth saying,
      // because building the mirror image is a second index paid for forever --
      // but it is a WARNING, since the two are not interchangeable for anything
      // that depends on physical order, and this tool does not know what else
      // reads them.
      if (comparable && same_columns && same_include && same_opclasses &&
          !same_order && ex_pred == want_pred &&
          ex.value("is_unique", false) == unique &&
          is_full_reverse(ex_order, want_order)) {
        plan.warnings.push_back(
            "\"" + name + "\" is the exact reverse of the existing index \"" +
            it.key() + "\" on " + qualified +
            ". A btree scans backwards at the same cost, so that index already "
            "serves this ordering; build this one only if something depends on "
            "the physical order rather than the sort it can produce.");
        continue;
      }

      // Storage parameters are part of what was asked for, so adopting or
      // renaming an index built with others would report the spec satisfied
      // with the wrong index.
      const bool same_options = cmp.same_options;
      if (comparable && same_columns && same_include && same_opclasses &&
          same_order && ex.value("is_unique", false) == unique && !same_options &&
          ex_pred == want_pred) {
        plan.warnings.push_back(
            "\"" + name + "\" has the same columns, method and predicate as the "
            "existing index \"" + it.key() + "\" on " + qualified +
            ", but different storage parameters ([" +
            detail::join(catalog_index_options(ex), ", ") + "] there, [" +
            detail::join(index_options(in.body), ", ") +
            "] here), so it is built as a second index. Drop the other one "
            "afterwards if this replaces it.");
        continue;
      }
      const bool same_shape = cmp.same_shape();

      // Same columns, predicates that did not normalise to the same string.
      // Equivalence is not provable here, so this warns and names both rather
      // than refusing on a guess.
      //
      // But only when BOTH are non-empty. A full index and a partial index are
      // definitively different -- one covers rows the other does not -- so
      // there is no ambiguity to report, and warning about it would be noise
      // on every narrow index built beside a partial one.
      const bool both_partial = !ex_pred.empty() && !want_pred.empty();
      if (same_shape && ex_pred != want_pred && both_partial) {
        plan.warnings.push_back(
            "\"" + name + "\" has the same columns and method as the existing "
            "index \"" + it.key() + "\" on " + qualified +
            ", but their predicates differ as written: this spec has [" +
            (where.empty() ? "none" : where) + "] and the existing index has [" +
            (ex.value("predicate", "").empty() ? "none" : ex.value("predicate", "")) +
            "]. If those are equivalent, this would be a duplicate. pg_licht "
            "duplicateIndexes compares them properly.");
        continue;
      }
      if (same_shape && ex_pred != want_pred) continue;  // definitively different
      if (same_shape) {
        const auto policy = in.body.value("on_equivalent_index", "rename");

        // Renaming a constraint-backed index renames the CONSTRAINT too --
        // measured on 18.6. Turning a primary key called orders_pkey into
        // orders_open_by_region_idx is not a name correction, it is a
        // different and much larger change, so it is never done implicitly.
        if (ex.value("constraint_backed", false)) {
          step.action = Action::kConflict;
          step.why = "an equivalent index already exists as " + it.key() +
                     ", and it backs a constraint";
          plan.conflicts.push_back(
              "\"" + name + "\" duplicates \"" + it.key() + "\" on " + qualified +
              ", which backs a constraint. Renaming it would rename the "
              "constraint as well, which is a larger change than adopting an "
              "index name, so pg_laswell will not do it implicitly. Drop this "
              "intent: the constraint's index already serves these lookups.");
          return;
        }

        if (policy == "refuse") {
          step.action = Action::kConflict;
          step.why = "an index identical to this one already exists as " + it.key();
          plan.conflicts.push_back(
              "\"" + name + "\" would duplicate the existing index \"" + it.key() +
              "\" on " + qualified + ": same method, same columns (" +
              detail::join(columns, ", ") +
              "), same predicate. A redundant index costs write time on every "
              "INSERT, UPDATE and DELETE for as long as it exists.");
          return;
        }

        if (policy == "adopt") {
          step.action = Action::kSatisfied;
          step.why = "an equivalent index already exists as " + it.key() +
                     "; adopted where it is, nothing renamed";
          step.detail["adopted"] = it.key();
          return;
        }

        // rename: converge the name. The same spec then creates the index on a
        // database that lacks it and corrects the name on one where it was
        // made by hand -- which is the point of a migration repository.
        step.txn_class = TxnClass::kOptional;
        step.lock = "ShareUpdateExclusiveLock on the index; the table is not "
                    "locked at all";
        step.sql.push_back("ALTER INDEX " + detail::quote_identifier(in.schema()) + "." +
                           detail::quote_identifier(it.key()) +
                           " RENAME TO " + detail::quote_identifier(name) + ";");
        step.sql.push_back("COMMENT ON INDEX " + detail::quote_identifier(in.schema()) + "." + detail::quote_identifier(name) +
                           " IS " +
                           detail::quote_literal(in.body.value("comment", "")) + ";");
        step.why = "an equivalent index already exists as \"" + it.key() +
                   "\" (same method, columns and predicate); renaming it to the "
                   "declared name rather than building a second one";
        step.detail["renamed_from"] = it.key();
        step.detail["risk"] =
            "the old name may be referenced outside the database -- a "
            "monitoring dashboard, a planner hint, a deployment script. "
            "pg_laswell cannot see those. Set on_equivalent_index to \"adopt\" "
            "to leave the name alone.";
        return;
      }
      // The planned index is a prefix of an existing one: the existing index
      // already serves these lookups.
      if (ex_cols.size() > columns.size() &&
          std::equal(columns.begin(), columns.end(), ex_cols.begin())) {
        plan.warnings.push_back(
            "\"" + name + "\" on (" + detail::join(columns, ", ") +
            ") is a prefix of the existing index \"" + it.key() + "\" on (" +
            detail::join(ex_cols, ", ") +
            "), which already serves those lookups. Build it only if the "
            "narrower index is wanted for its size. pg_licht evaluateIndex "
            "will say whether the planner would actually use it.");
      }
      // The planned index is a superset: the existing one becomes redundant.
      if (columns.size() > ex_cols.size() &&
          std::equal(ex_cols.begin(), ex_cols.end(), columns.begin())) {
        plan.warnings.push_back(
            "\"" + name + "\" on (" + detail::join(columns, ", ") +
            ") makes the existing index \"" + it.key() + "\" on (" +
            detail::join(ex_cols, ", ") +
            ") redundant. Dropping it afterwards is a separate migration; "
            "pg_licht duplicateIndexes confirms the redundancy and "
            "evaluateIndex hide will say whether anything still needs it.");
      }
    }
  }

  long long size = table_size_bytes(t);
  bool measured = t.contains("size_measured");
  // A module may know the data better than the relation's own reading: a
  // TimescaleDB hypertable's parent holds no rows, so relpages says 0 and the
  // build would be planned as a tiny one -- measured, a plain build then holds
  // ShareLock on the parent and every chunk until it ends.
  std::string traits_by;
  const auto traits = index_traits(obs, qualified, in, traits_by);
  if (traits.answered && traits.size_bytes >= 0) {
    size = traits.size_bytes;
    measured = true;
  }
  const int waiters = t.value("lock_waiters", 0);
  const bool partitioned = t.value("kind", "") == "partitioned_table";

  // S4, measured 2026-09-05 on 18.6: CREATE INDEX CONCURRENTLY is refused
  // outright on a partitioned parent. The recipe builds concurrently on each
  // partition, creates the parent index ON ONLY -- ShareLock on a relation
  // holding no data, so brief -- and attaches each child.
  //
  // The parent index stays indisvalid = false until EVERY partition is
  // attached, measured, which is why the last step verifies it: a recipe that
  // stopped after the attaches would leave an index that exists and is not
  // used, and nothing would say so.
  if (partitioned) {
    handed_off = true;
    plan_partitioned_index(in, t, plan, out, step);
    // A refusal still needs a step to carry it.
    if (step.action == Action::kConflict) out.push_back(step);
    return;
  }

  std::string columns_sql = detail::join(quoted_columns, ", ");
  // INCLUDE sits between the key list and WHERE. Covering columns are stored
  // but not keyed, so they answer a query from the index without ordering or
  // restricting anything.
  std::string include_sql;
  if (!include_columns.empty()) {
    std::vector<std::string> quoted_include;
    for (const auto& c : include_columns) {
      quoted_include.push_back(detail::quote_identifier(c));
    }
    include_sql = " INCLUDE (" + detail::join(quoted_include, ", ") + ")";
  }
  // WITH sits after INCLUDE and before WHERE, which is the grammar's order.
  const std::string tail = " ON " + sql_rel + " USING " + method + " (" +
                           columns_sql + ")" + include_sql + index_with_sql(in.body) +
                           (where.empty() ? "" : " WHERE " + where) + ";";

  // The rule that replaces a hardcoded size ceiling (S12). A plain build takes
  // ShareLock for its whole duration, so what matters is not the size but how
  // long that lock is held against how long the application can survive it.
  // Size enters only through build time, which is the only way it was ever
  // relevant: an idle 100 GB table is safe to build plainly, and a hot 10 MB
  // table is not.
  const long long kPlainCeilingBytes = 64LL * 1024 * 1024;
  const bool small_enough = size < kPlainCeilingBytes;
  const bool quiet = waiters == 0;
  const bool plain = small_enough && quiet && !unique;

  if (rebuild_after_drop) {
    // Where a concurrent drop is not possible (a hypertable: measured, "DROP
    // INDEX CONCURRENTLY does not support dropping multiple objects"), the
    // invalid index goes with a plain DROP.
    // And where the build itself is plain -- one transaction, on a small quiet
    // table -- the drop joins it: DROP INDEX CONCURRENTLY cannot run inside a
    // transaction block (measured), and dropped and rebuilt in one transaction
    // the table is never without the index.
    step.sql.push_back(std::string((traits.answered && !traits.concurrent) || plain
                                       ? "DROP INDEX "
                                       : "DROP INDEX CONCURRENTLY ") +
                       detail::quote_identifier(in.schema()) + "." +
                       detail::quote_identifier(name) + ";");
    step.detail["recovering_invalid_index"] = true;
  }

  // Recorded when the module changed the BUILD -- no concurrency, or the size
  // that decides plain against concurrent -- not when it only asked for memory
  // (memory_wanted_by, below), which leaves the build as core chose it.
  if (traits.answered && (!traits.concurrent || traits.size_bytes >= 0)) {
    step.detail["index_build_by"] = traits_by;
    if (traits.rows >= 0) step.detail["rows"] = traits.rows;
  }
  const std::string scope = traits.scope.empty() ? qualified : traits.scope;

  if (traits.answered && !traits.concurrent && !plain && !unique && !rebuild_after_drop &&
      !traits.parts.empty() && index_parts_missing(traits, name) >= 0) {
    // No concurrent build on the table itself, but one on each of its parts.
    handed_off = true;
    const auto before = out.size();
    plan_index_by_parts(in, traits, traits_by, using_tail, /*parent_exists=*/false, plan, out);
    // Each part's build is a build: the memory asked for is the whole
    // table's, which is the most any one part can need.
    for (auto s = before; s < out.size(); ++s) {
      if (out[s].txn_class == TxnClass::kForbidden && out[s].kind == in.kind_name) {
        detail::raise_build_memory(out[s], traits, obs, cfg);
      }
    }
    return;
  }
  if (traits.answered && !traits.concurrent && !plain) {
    // No concurrent build here. Two ways remain, and the reading says which.
    const bool per_part = !traits.per_part_option.empty() &&
                          (!unique || traits.per_part_unique);
    if (per_part) {
      // One part at a time, each in its own transaction: ShareLock on one
      // chunk while it builds, the rest writable. Cannot run in a transaction
      // block (measured), and a failure partway leaves the parent index
      // INVALID with some parts built -- the same shape as a failed CIC, so the
      // same verification and recovery apply.
      std::string with_sql = index_with_sql(in.body);
      const auto opt = per_part_option_sql(traits.per_part_option);
      with_sql = with_sql.empty() ? " WITH (" + opt + ")"
                                  : with_sql.substr(0, with_sql.size() - 1) + ", " + opt + ")";
      step.txn_class = TxnClass::kForbidden;
      step.lock = "ShareLock on one part at a time, each in its own transaction (" +
                  scope + ")";
      step.sql.push_back("CREATE " + std::string(unique ? "UNIQUE " : "") + "INDEX " +
                         detail::quote_identifier(name) + " ON " + sql_rel + " USING " +
                         method + " (" + columns_sql + ")" + include_sql + with_sql +
                         (where.empty() ? "" : " WHERE " + where) + ";");
      // The module's own option means nothing on a plain copy: the definition
      // is checked there without it.
      check_on_empty_copy(step, sql_rel,
                          "CREATE " + std::string(unique ? "UNIQUE " : "") + "INDEX " +
                              detail::quote_identifier(name) + " ON " + detail::kEmptyCopy +
                              " USING " + method + " (" + columns_sql + ")" + include_sql +
                              index_with_sql(in.body) +
                              (where.empty() ? "" : " WHERE " + where) + ";");
      step.why = "size " + detail::human_bytes(size) + (waiters > 0 ? ", " +
                 std::to_string(waiters) + " lock waiters" : "") +
                 ", and " + traits_by + " says a concurrent build is not possible "
                 "here -> built one part at a time (" + opt + ")";
      step.detail["must_verify_valid"] = true;
      step.detail["failure_mode"] =
          "a build that fails partway leaves the index INVALID with some parts "
          "built; the next step reads indisvalid, and a re-plan drops it with a "
          "plain DROP INDEX before rebuilding";
    } else {
      // Unique, where the per-part option refuses UNIQUE (measured on
      // TimescaleDB: "cannot use timescaledb.transaction_per_chunk with UNIQUE
      // or PRIMARY KEY"): only a plain build remains, and it blocks writes on
      // all of it for as long as it runs. Said, not hidden.
      step.txn_class = TxnClass::kOptional;
      step.lock = "ShareLock on " + scope + " (blocks writes for the whole build)";
      step.sql.push_back("CREATE " + std::string(unique ? "UNIQUE " : "") + "INDEX " +
                         detail::quote_identifier(name) + tail);
      step.why = "size " + detail::human_bytes(size) + ", and " + traits_by +
                 " says neither a concurrent build nor a per-part one can build "
                 "this index here -> plain build";
      plan.warnings.push_back(
          "\"" + name + "\" on " + qualified + " can only be built plainly: " +
          traits_by + " allows no concurrent build here" +
          (unique && !traits.per_part_option.empty()
               ? ", and its per-part build refuses a UNIQUE index"
               : "") +
          ". Writes to " + scope + " block for the whole build, over " +
          detail::human_bytes(size) + ". Schedule it for a quiet window.");
    }
    // A plain build of any size, because the module allows no other: writes
    // wait for the whole of it, in the dry run as in the job.
    if (!(small_enough && quiet)) {
      do_not_rehearse(step, detail::kHeavyNotRehearsed, /*leaves_gap=*/true);
    }
  } else if (plain) {
    step.txn_class = TxnClass::kOptional;
    step.lock = "ShareLock (blocks writes for the whole build)";
    step.sql.push_back("CREATE INDEX " + detail::quote_identifier(name) + tail);
    step.why = "size " + detail::human_bytes(size) + " < 64 MiB ceiling, " +
               std::to_string(waiters) + " lock waiters -> plain build " +
               "(transactional, cannot leave an invalid index)";
  } else {
    // CIC is txn_forbidden, and that forces a transaction-group boundary. The
    // rendered plan shows that boundary, because it is exactly where
    // atomicity ends and a reader needs to see it.
    step.txn_class = TxnClass::kForbidden;
    step.lock = "ShareUpdateExclusiveLock (two table scans)";
    step.sql.push_back("CREATE " + std::string(unique ? "UNIQUE " : "") +
                       "INDEX CONCURRENTLY " + detail::quote_identifier(name) + tail);
    std::string reason;
    if (!small_enough) reason = "size " + detail::human_bytes(size) + " >= 64 MiB ceiling";
    else if (!quiet) reason = std::to_string(waiters) + " lock waiters already on the table";
    else reason = "unique index; a failed plain build would hold ShareLock for the whole scan";
    step.why = reason + " -> concurrent build";
    step.detail["must_verify_valid"] = true;
    step.detail["failure_mode"] =
        "a failed CREATE INDEX CONCURRENTLY leaves an INVALID index that still "
        "appears in pg_indexes; the next step reads indisvalid, and a re-plan "
        "will DROP INDEX CONCURRENTLY before rebuilding";
  }

  detail::raise_build_memory(step, traits, obs, cfg);

  step.sql.push_back("COMMENT ON INDEX " + detail::quote_identifier(in.schema()) + "." + detail::quote_identifier(name) + " IS " +
                     detail::quote_literal(in.body.value("comment", "")) + ";");
  step.detail["schema"] = in.schema();
  step.detail["index"] = name;
  step.detail["qualified"] = qualified;
  step.detail["size_bytes"] = size;
  step.detail["size_source"] =
      traits.answered && traits.size_bytes >= 0 ? traits_by
      : measured                                ? "measured"
                                                : "estimate";
  step.detail["estimated_from"] = t.value("estimated_from", json());
  step.detail["lock_waiters"] = waiters;
  (void)cfg;
}


// Vendor module planners. PURE, like everything else in this file:
// planner_purity_check.cpp fails the build if pqxx reaches here, and that check
// covers modules/*/plan.h too. Nothing will fail the build if a module sneaks
// in a non-determinism, so that part is discipline.
#include "modules/enabled_guard_headers.h"
#include "modules/enabled_planners.h"

// The partitioned-index recipe. Emitted as separate steps because each
// concurrent build must run outside a transaction block, and they run one at a
// time rather than together: two concurrent builds on one parent's children
// contend for the same catalog rows without buying any parallelism worth
// having.
namespace detail {
// "RANGE (at)" or "LIST (region, kind)" -> the key's columns. Empty when any
// part of the key is an expression, which no unique key can contain.
inline std::vector<std::string> partition_key_columns(const std::string& partkeydef) {
  const auto open = partkeydef.find('(');
  const auto close = partkeydef.rfind(')');
  if (open == std::string::npos || close == std::string::npos || close < open) return {};
  const std::string inner = partkeydef.substr(open + 1, close - open - 1);
  if (inner.find('(') != std::string::npos) return {};
  std::vector<std::string> columns;
  std::size_t at = 0;
  while (at <= inner.size()) {
    auto comma = inner.find(',', at);
    if (comma == std::string::npos) comma = inner.size();
    std::string part = inner.substr(at, comma - at);
    const auto first = part.find_first_not_of(' ');
    if (first == std::string::npos) return {};
    part = part.substr(first);
    // The column, without an operator class or a collation after it.
    std::string column;
    if (part[0] == '"') {
      const auto end = part.find('"', 1);
      if (end == std::string::npos) return {};
      column = part.substr(1, end - 1);
    } else {
      column = part.substr(0, part.find(' '));
    }
    columns.push_back(column);
    at = comma + 1;
  }
  return columns;
}
}  // namespace detail

inline void plan_partitioned_index(const Intent& in, const json& t, Plan& plan,
                                   std::vector<Step>& out, Step& parent_step) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto name = in.body.value("name", "");
  const auto method = in.body.value("method", "btree");
  const auto where = in.body.value("where", "");
  const bool unique = in.body.value("unique", false);

  // The key as the plain path reads it: a column may be a name alone or carry
  // a direction, an operator class or be an expression. Read here as strings
  // only, an object failed the whole plan with a JSON type error, and INCLUDE
  // was left out of the parent's index and of every partition's without a
  // word -- a different index from the one specified.
  //
  // `columns` holds names for the partition-key check, with an EMPTY name for
  // an expression, which can never be a partition column.
  const auto keys = index_columns(in.body);
  std::vector<std::string> columns;
  for (const auto& k : keys) columns.push_back(k.name);
  std::vector<std::string> quoted_columns;
  for (const auto& k : keys) quoted_columns.push_back(index_column_sql(k));
  const std::string cols = detail::join(quoted_columns, ", ");
  std::string include_sql;
  if (in.body.contains("include")) {
    std::vector<std::string> q;
    for (const auto& c : in.body.value("include", json::array())) {
      q.push_back(detail::quote_identifier(c.get<std::string>()));
    }
    if (!q.empty()) include_sql = " INCLUDE (" + detail::join(q, ", ") + ")";
  }
  const std::string tail = " USING " + method + " (" + cols + ")" + include_sql +
                           index_with_sql(in.body) +
                           (where.empty() ? "" : " WHERE " + where);

  const auto partitions = t.value("partitions", json::array());
  // No partitions: nothing to build on, and one statement on the parent is a
  // catalog change that is valid at once -- as the constraint recipes have it.
  // It was refused ("create the index once there is something to build it
  // on"), though PostgreSQL accepts it, it costs nothing, and it is what lets
  // a later ATTACH PARTITION find the partition's own index equal and attach
  // it without building anything.
  //
  // A unique one still has to hold the partition key, checked below; so this
  // comes after that check.
  const auto on_empty_parent = [&]() {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kOptional;
    s.lock = "ShareLock on " + qualified + ", which has no partitions and holds no data";
    s.sql.push_back(std::string("CREATE ") + (unique ? "UNIQUE " : "") + "INDEX " +
                    detail::quote_identifier(name) + " ON " + sql_rel + tail + ";");
    s.sql.push_back("COMMENT ON INDEX " + detail::quote_identifier(in.schema()) + "." +
                    detail::quote_identifier(name) + " IS " +
                    detail::quote_literal(in.body.value("comment", "")) + ";");
    s.why = qualified + " is partitioned and has no partitions yet, so the index is a "
            "catalog entry, valid at once; a partition attached later brings its own "
            "index of the same definition, or has one built for it by the attach";
    s.detail["index"] = name;
    s.detail["schema"] = in.schema();
    out.push_back(std::move(s));
  };

  // A unique index on a partitioned table must include every partition column
  // (measured: "unique constraint on partitioned table must include all
  // partitioning columns"), and cannot exist at all when the key is an
  // expression. Said here, in PostgreSQL's words, rather than by the last
  // step of the recipe.
  if (unique) {
    const auto partkey = t.value("partition_key", std::string());
    const auto key = detail::partition_key_columns(partkey);
    std::string missing;
    for (const auto& k : key) {
      if (std::find(columns.begin(), columns.end(), k) == columns.end()) {
        missing = k;
        break;
      }
    }
    if (key.empty() || !missing.empty()) {
      parent_step.action = Action::kConflict;
      parent_step.why = key.empty()
                            ? "the partition key of " + qualified + " is an expression"
                            : "the key does not contain the partition column " + missing;
      plan.conflicts.push_back(
          "\"" + name + "\" is UNIQUE on " + qualified + ", partitioned by " + partkey +
          (key.empty()
               ? ". PostgreSQL allows no unique index on a table whose partition key "
                 "includes an expression."
               : ", and its columns (" + detail::join(columns, ", ") + ") do not contain " +
                     missing + ". PostgreSQL: \"unique constraint on partitioned table "
                     "must include all partitioning columns\". Add " + missing +
                     " to the index."));
      return;
    }
  }
  if (partitions.empty()) {
    on_empty_parent();
    return;
  }
  // A partition that is itself partitioned takes no concurrent build either:
  // the recipe would fail there, in the job.
  for (const auto& part : t.value("partition_parts", json::array())) {
    if (!part.value("partitioned", false)) continue;
    parent_step.action = Action::kConflict;
    parent_step.why = part.value("relation", "") + " is itself partitioned";
    plan.conflicts.push_back(
        "\"" + name + "\" on " + qualified + ": its partition " + part.value("relation", "") +
        " is itself partitioned, so no index can be built on it concurrently. "
        "Create the index on " + part.value("relation", "") +
        " first, in an intent of its own, is not enough -- this recipe builds and "
        "attaches an index of its own name on each partition -- so build this one by "
        "hand, as PostgreSQL's documentation of partitioned tables describes.");
    return;
  }

  // What each partition already has (catalog.h, partition_parts), by relation.
  // A reading without it -- an older one, or one written by hand -- has none,
  // and the recipe then builds on every partition, as it always did.
  std::map<std::string, json> part_indexes;
  for (const auto& part : t.value("partition_parts", json::array())) {
    part_indexes[part.value("relation", "")] = part.value("indexes", json::object());
  }
  const auto wanted = index_wanted(in.body);
  const auto policy = in.body.value("on_equivalent_index", "rename");
  const auto fail = [&](const std::string& why, const std::string& conflict) {
    parent_step.action = Action::kConflict;
    parent_step.why = why;
    plan.conflicts.push_back(conflict);
  };

  // One entry per partition: the index that will be attached there, and what
  // has to happen before it can be.
  //
  // Reported from the field: a table with valid indexes became a partition,
  // the same indexes were declared on the partitioned parent, and the recipe
  // built each one again beside the one that was there -- over 91.7 million
  // rows in one case -- because it read nothing of a partition's indexes. Nor
  // could it resume: an index it had itself built under its own name was
  // planned again under that name, which fails on a name in use.
  struct Part {
    std::string relation;
    std::string schema;
    std::string index;        // the name attached
    std::string rename_from;  // an equal index to rename to `index` first
    std::string taken;        // an equal index attached under its own name
    bool build = false;
    bool drop_invalid = false;
    bool attached = false;
  };
  std::vector<Part> parts;
  for (const auto& p : partitions) {
    Part part;
    part.relation = p.get<std::string>();
    part.schema = part.relation.substr(0, part.relation.find('.'));
    const auto bare = part.relation.substr(part.relation.find('.') + 1);
    const auto child = bare + "_" + name;
    const json indexes = part_indexes.count(part.relation) != 0
                             ? part_indexes[part.relation] : json::object();

    // 1. The name the recipe gives it is there already: the name is the
    // identity, as it is for an index on a plain table. Valid, it is this
    // recipe's own work from an earlier attempt and is not built again;
    // invalid, a concurrent build did not finish, and it is dropped and built.
    if (indexes.contains(child)) {
      const auto& ix = indexes[child];
      const auto attached_to = ix.value("attached_to", json());
      if (attached_to.is_string() && attached_to.get<std::string>() != name) {
        fail("\"" + child + "\" on " + part.relation + " is attached to another index",
             "the index \"" + child + "\" on " + part.relation + " is already attached to \"" +
                 attached_to.get<std::string>() + "\", so it cannot be attached to \"" + name +
                 "\". Use another index name.");
        return;
      }
      part.index = child;
      part.attached = attached_to.is_string();
      if (!ix.value("is_valid", ix.value("valid", false))) {
        part.build = true;
        part.drop_invalid = true;
      }
      parts.push_back(std::move(part));
      continue;
    }

    // 2. No index of that name, but one that IS the index asked for, by the
    // comparison a plain table gets (compare_index). One that is attached to
    // some other parent index is not free to take.
    std::string equal;
    std::vector<std::string> others;
    for (auto it = indexes.begin(); it != indexes.end(); ++it) {
      if (it.value().value("attached_to", json()).is_string()) continue;
      if (!compare_index(it.value(), wanted).identical(wanted)) continue;
      if (equal.empty()) equal = it.key();
      else others.push_back(it.key());
    }
    if (!equal.empty() && policy == "refuse") {
      fail("an index identical to this one already exists on " + part.relation + " as " + equal,
           "\"" + name + "\" on " + qualified + " would duplicate the existing index \"" + equal +
               "\" on its partition " + part.relation +
               ": same method, same columns, same predicate. on_equivalent_index is "
               "\"refuse\"; \"rename\" or \"adopt\" attaches that index and builds nothing.");
      return;
    }
    if (!others.empty()) {
      plan.warnings.push_back(
          part.relation + " has more than one index equal to \"" + name + "\": \"" + equal +
          "\" is taken, and " + detail::join(others, ", ") +
          " stay as they are, each a duplicate paid for on every write. pg_licht "
          "duplicateIndexes lists them.");
    }
    if (!equal.empty()) {
      // An index that backs a constraint is never renamed, whatever the policy:
      // renaming it renames the constraint (measured on 18.6). It attaches as
      // it is -- measured on 18: a partition's UNIQUE constraint index attached
      // to a plain unique parent index, and the parent became valid.
      const bool backs = indexes[equal].value("constraint_backed", false);
      if (policy == "adopt" || backs) {
        part.index = equal;
        part.taken = equal;
      } else {
        part.index = child;
        part.rename_from = equal;
      }
      parts.push_back(std::move(part));
      continue;
    }

    // 3. Nothing to take: it is built, concurrently, on the partition itself.
    part.index = child;
    part.build = true;
    parts.push_back(std::move(part));
  }

  // Deterministic rather than truncated: a truncated name would differ between
  // two runs that both "succeeded", and the idempotence check keys on the name.
  for (const auto& part : parts) {
    if (!part.taken.empty() || part.index.size() <= 63) continue;
    fail("a per-partition index name would exceed 63 bytes",
         "the per-partition index for " + part.relation + " would be named \"" + part.index +
             "\", which PostgreSQL would truncate at 63 bytes -- and a truncated "
             "name is not deterministic, so two runs could disagree about whether "
             "the index exists. Use a shorter index name.");
    return;
  }

  const auto sql_index = [](const Part& part, const std::string& index) {
    return detail::quote_identifier(part.schema) + "." + detail::quote_identifier(index);
  };

  // The builds, each outside any transaction and on its own.
  std::size_t n = 0;
  for (const auto& part : parts) {
    ++n;
    if (!part.build) continue;
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kForbidden;
    s.own_transaction = true;
    s.lock = "ShareUpdateExclusiveLock on " + part.relation;
    // An index left INVALID by a build that was interrupted: dropped the way
    // it was made, and built again.
    if (part.drop_invalid) {
      s.sql.push_back("DROP INDEX CONCURRENTLY " + sql_index(part, part.index) + ";");
      s.detail["recovering_invalid_index"] = true;
    }
    s.sql.push_back(std::string("CREATE ") + (unique ? "UNIQUE " : "") +
                    "INDEX CONCURRENTLY " + detail::quote_identifier(part.index) + " ON " +
                    detail::quote_qualified(part.relation) + tail + ";");
    s.why = "partition " + std::to_string(n) + " of " + std::to_string(parts.size()) +
            ": CREATE INDEX CONCURRENTLY is refused on the parent, so each "
            "partition is built separately and concurrently";
    s.detail["partition"] = part.relation;
    s.detail["index"] = part.index;
    s.detail["schema"] = part.schema;
    out.push_back(std::move(s));
  }

  // Everything from here is one transaction: the renames, the parent's index,
  // the attachments and the check that the parent is valid. Measured on 18: a
  // rename, CREATE INDEX ... ON ONLY and ATTACH PARTITION in one transaction
  // leave the parent valid. So a check that fails takes the renames back with
  // the rest, and PostgreSQL is the last judge of "equal": an attachment whose
  // definition does not match is refused ("The index definitions do not
  // match"), in a transaction, where the dry run finds it too.
  bool group_started = false;
  const auto in_group = [&](Step& s) {
    if (!group_started) s.own_transaction = true;
    group_started = true;
  };

  n = 0;
  for (const auto& part : parts) {
    ++n;
    if (part.rename_from.empty()) continue;
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kOptional;
    in_group(s);
    s.lock = "ShareUpdateExclusiveLock on the index; the partition is not locked at all";
    s.sql.push_back("ALTER INDEX " + sql_index(part, part.rename_from) + " RENAME TO " +
                    detail::quote_identifier(part.index) + ";");
    s.why = "partition " + std::to_string(n) + " of " + std::to_string(parts.size()) +
            ": an equivalent index already exists as \"" + part.rename_from +
            "\" (same method, columns and predicate); renamed to the name this recipe "
            "gives a partition's index rather than built a second time";
    s.detail["partition"] = part.relation;
    s.detail["renamed_from"] = part.rename_from;
    s.detail["renamed_to"] = part.index;
    s.detail["risk"] =
        "the old name may be referenced outside the database -- a monitoring "
        "dashboard, a planner hint, a deployment script. pg_laswell cannot see "
        "those. Set on_equivalent_index to \"adopt\" to leave the name alone.";
    out.push_back(std::move(s));
  }

  // The parent's own index. One that is there and INVALID is this recipe's,
  // from an attempt that stopped before every partition was attached: it is
  // not created again, and what is missing below is done.
  const bool parent_exists = t.value("indexes", json::object()).contains(name);
  if (!parent_exists) {
    Step parent;
    parent.kind = in.kind_name;
    parent.txn_class = TxnClass::kOptional;
    in_group(parent);
    parent.lock = "ShareLock on " + qualified + ", which holds no data itself";
    parent.sql.push_back(std::string("CREATE ") + (unique ? "UNIQUE " : "") + "INDEX " +
                         detail::quote_identifier(name) + " ON ONLY " + sql_rel + tail + ";");
    parent.sql.push_back("COMMENT ON INDEX " + detail::quote_identifier(in.schema()) + "." + detail::quote_identifier(name) + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
    parent.why =
        "ON ONLY means the parent index is a catalog entry with no data, so this "
        "scans nothing. It stays INVALID until every partition is attached";
    parent.detail["index"] = name;
    parent.detail["schema"] = in.schema();
    out.push_back(std::move(parent));
  }

  n = 0;
  for (const auto& part : parts) {
    ++n;
    if (part.attached) continue;
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kOptional;
    in_group(s);
    // Measured on 18.6: AccessExclusiveLock on the partition's index,
    // ShareUpdateExclusiveLock on the parent index, AccessShareLock on both
    // tables.
    s.lock = "AccessExclusiveLock on the partition's index and "
             "ShareUpdateExclusiveLock on the parent index, briefly";
    s.sql.push_back("ALTER INDEX " + detail::quote_identifier(in.schema()) + "." + detail::quote_identifier(name) +
                    " ATTACH PARTITION " + sql_index(part, part.index) + ";");
    s.why = "attach " + std::to_string(n) + " of " + std::to_string(parts.size()) +
            "; the parent index becomes valid only when the last one lands";
    if (!part.taken.empty()) {
      s.why += ". \"" + part.taken + "\" is an equivalent index the partition already "
               "had, attached under the name it has: nothing is built and nothing renamed";
      s.detail["adopted"] = part.taken;
    }
    s.detail["partition"] = part.relation;
    // What it attaches is built by a step above that no transaction can run.
    // A rehearsal that tried it failed on an index that was never built, and
    // reported the whole specification as "incomplete": reported from the
    // field, with a non-zero exit and no word of which step.
    if (part.build) {
      never_rehearse(s, "it attaches the index a concurrent build above makes, and a "
                        "rehearsal cannot make that build");
    }
    out.push_back(std::move(s));
  }

  Step verify;
  verify.kind = "verify_index_valid";
  verify.txn_class = TxnClass::kOptional;
  in_group(verify);
  verify.lock = "none (catalog read)";
  verify.why =
      "a partitioned index that is missing even one attachment exists, is "
      "INVALID, and is never used -- and nothing else would say so";
  verify.detail = json{{"schema", in.schema()}, {"index", name}};
  out.push_back(std::move(verify));
}

// --- add_check_constraint --------------------------------------------------
//
// The same two-step shape as a foreign key, and for the same measured reason: a
// validating ADD holds its lock for the whole scan, while NOT VALID plus
// VALIDATE holds the strong lock for a catalog change only and does the scan
// under ShareUpdateExclusiveLock, which blocks neither reads nor writes.
inline void plan_add_check_constraint(const Intent& in, const Observations& obs,
                                      Plan& plan, std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto name = in.body.value("name", "");
  const auto expression = in.body.value("expression", "");

  if (!t.value("exists", false)) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = qualified + " does not exist";
    plan.conflicts.push_back(s.why);
    out.push_back(std::move(s));
    return;
  }

  std::string traits_by;
  const auto traits = constraint_traits(obs, qualified, traits_by);
  if (traits.answered && !traits.separate_validation) {
    Step one;
    one.kind = in.kind_name;
    one.sql.push_back("ALTER TABLE " + sql_rel + " ADD CONSTRAINT " +
                      detail::quote_identifier(name) + " CHECK (" + expression + ");");
    validate_in_one_step(one, plan, traits, traits_by, qualified,
                         "check constraint \"" + name + "\"", "AccessExclusiveLock",
                         "Reads and writes on");
    one.detail["constraint"] = name;
    out.push_back(std::move(one));
    return;
  }

  // An earlier attempt may have committed the NOT VALID add and failed at its
  // VALIDATE -- on a violating row, which the dry run no longer looks for. The
  // constraint is then there, and adding it again would fail on its name.
  const auto have = detail::constraint_state(t, name);
  if (have == detail::ConstraintState::kValid) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kSatisfied;
    s.why = "constraint " + name + " already exists on " + qualified + " and is valid";
    out.push_back(std::move(s));
    return;
  }

  Step add;
  add.kind = in.kind_name;
  add.txn_class = TxnClass::kRequired;
  add.own_transaction = true;
  // Measured on 18.6: ADD CONSTRAINT ... CHECK takes AccessExclusiveLock,
  // NOT VALID or not. Only a foreign key gets the weaker ShareRowExclusiveLock.
  // This said ShareRowExclusiveLock until a field report sampled pg_locks under
  // load and found readers queued behind it.
  add.lock = "AccessExclusiveLock, briefly: reads and writes wait while it is "
             "requested and held; NOT VALID means no scan";
  add.sql.push_back("ALTER TABLE " + sql_rel + " ADD CONSTRAINT " + detail::quote_identifier(name) +
                    " CHECK (" + expression + ") NOT VALID;");
  add.why = "step 1 of 2: NOT VALID costs no scan, so the exclusive lock is held "
            "for the catalog change only. It still has to be GRANTED: behind a "
            "long transaction or an autovacuum on the table it waits, and every "
            "reader and writer queues behind it until lock_timeout";
  add.detail["constraint"] = name;
  weaker_lock_first(add, {sql_rel});
  const bool resuming = have == detail::ConstraintState::kNotValid;
  if (!resuming) out.push_back(std::move(add));

  Step validate;
  validate.kind = in.kind_name;
  validate.txn_class = TxnClass::kRequired;
  validate.own_transaction = true;
  validate.lock = "ShareUpdateExclusiveLock -- does NOT block reads or writes";
  validate.sql.push_back("ALTER TABLE " + sql_rel + " VALIDATE CONSTRAINT " + detail::quote_identifier(name) + ";");
  validate.why = resuming
      ? "the constraint is already there, NOT VALID: an earlier attempt added it "
        "and did not finish validating. This resumes at the scan, under a lock "
        "the application can work through"
      : "step 2 of 2: the scan, under a lock the application can work "
        "through. Its own transaction, or step 1's lock would span it";
  validate.detail["constraint"] = name;
  do_not_rehearse(validate, detail::kScanNotRehearsed, /*leaves_gap=*/false);
  out.push_back(std::move(validate));
}

// --- the dependent-view rebuild --------------------------------------------
//
// Shared by alter_column_type and drop_column, which are the two changes
// PostgreSQL refuses outright when a view reads the column.
//
// Measured on 18.6 (spike S13), and both halves matter:
//
//   ALTER TABLE vt ALTER COLUMN a TYPE varchar(100)   -- from varchar(50)
//   ERROR: cannot alter type of a column used by a view or rule
//
// That change is measured as NO rewrite (relfilenode unchanged) and is still
// refused; it succeeds the moment the view is dropped. So the rebuild is not a
// consequence of the change being expensive -- it is a consequence of a view
// existing, and the size reasoning that decides a rewrite does not decide it.
//
// And a naive drop/recreate loses eight things silently -- comment, per-column
// comments, grants, COLUMN-level grants, reloptions, INSTEAD OF triggers, a
// materialized view's indexes, and the owner. The recreate succeeds, nothing
// errors, and an application loses SELECT. That is what makes this painful by
// hand, and it is the whole reason these steps exist.
namespace detail {

// Renders one aclitem -- "grantee=privs/grantor" -- as GRANT statements.
//
// PostgreSQL has no statement that restores an ACL, so the privileges have to
// be reconstructed one letter at a time. An empty grantee is PUBLIC, which is
// the entry most likely to be lost and least likely to be noticed.
// `column` renders a COLUMN-level grant, whose syntax is not the table form
// with a column list appended: it is GRANT <priv> (col) ON <rel> TO <role>, the
// list going after the PRIVILEGE. Getting that backwards produces a syntax
// error that no string comparison against our own output would have caught --
// only running it against PostgreSQL did.
inline std::vector<std::string> grants_from_aclitem(const std::string& item,
                                                    const std::string& on,
                                                    const std::string& column = "") {
  const auto eq = item.find('=');
  if (eq == std::string::npos) return {};
  const auto slash = item.find('/', eq);
  const std::string grantee = item.substr(0, eq);
  const std::string privs =
      item.substr(eq + 1, slash == std::string::npos ? std::string::npos
                                                     : slash - eq - 1);
  static const std::map<char, const char*> kPriv = {
      {'r', "SELECT"},     {'w', "UPDATE"},  {'a', "INSERT"},
      {'d', "DELETE"},     {'D', "TRUNCATE"},{'x', "REFERENCES"},
      {'t', "TRIGGER"}};
  std::vector<std::string> out;
  const std::string who = grantee.empty() ? "PUBLIC" : quote_identifier(grantee);
  for (std::size_t i = 0; i < privs.size(); ++i) {
    const auto it = kPriv.find(privs[i]);
    if (it == kPriv.end()) continue;
    const bool with_grant = i + 1 < privs.size() && privs[i + 1] == '*';
    out.push_back(std::string("GRANT ") + it->second +
                  (column.empty() ? "" : " (" + quote_identifier(column) + ")") +
                  " ON " + on + " TO " + who +
                  (with_grant ? " WITH GRANT OPTION;" : ";"));
  }
  return out;
}

// The views that must be rebuilt for a change to `column`, deepest first.
//
// A view reading a DIFFERENT column of the same table is left alone: it does
// not block the change, and rebuilding it would widen the blast radius for
// nothing. A view that reaches the table only through another view carries no
// column list of its own -- it is dragged in by its parent, which is why the
// level walk exists rather than a single-level lookup.
inline std::vector<std::pair<int, std::string>> views_to_rebuild(
    const json& dependent_views, const std::string& column) {
  // First pass: the views that read the column directly.
  std::set<std::string> affected;
  for (const auto& [name, v] : dependent_views.items()) {
    for (const auto& c : v.value("uses_columns", json::array())) {
      if (c.get<std::string>() == column) affected.insert(name);
    }
  }
  if (affected.empty()) return {};
  // Second pass: close over the view -> view edges. Anything reading something
  // already condemned comes down with it.
  //
  // An earlier version used depth as a proxy -- "anything at or below the
  // shallowest affected level" -- which is wrong, and its own test caught it:
  // two views can share a level and be entirely unrelated, so a view on a
  // column nobody is touching was being dropped and recreated for nothing.
  // Depth orders the rebuild; it does not decide membership.
  for (bool grew = true; grew;) {
    grew = false;
    for (const auto& [name, v] : dependent_views.items()) {
      if (affected.count(name) != 0) continue;
      for (const auto& d : v.value("depends_on", json::array())) {
        if (affected.count(d.get<std::string>()) != 0) {
          affected.insert(name);
          grew = true;
          break;
        }
      }
    }
  }
  std::vector<std::pair<int, std::string>> out;
  for (const auto& name : affected) {
    out.emplace_back(dependent_views[name].value("level", 1), name);
  }
  std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) {
    if (a.first != b.first) return a.first > b.first;  // deepest first
    return a.second < b.second;                        // then stable by name
  });
  return out;
}

// DROP statements for the stack, deepest first.
inline void emit_view_drops(const json& views,
                            const std::vector<std::pair<int, std::string>>& order,
                            Step& step) {
  for (const auto& [level, name] : order) {
    (void)level;
    const auto& v = views[name];
    const bool matview = v.value("kind", "") == "materialized";
    step.sql.push_back(std::string("DROP ") + (matview ? "MATERIALIZED VIEW " : "VIEW ") +
                       v.value("name", name) + ";");
  }
}

// CREATE statements plus every restore, shallowest first.
inline void emit_view_recreates(
    const json& views, const std::vector<std::pair<int, std::string>>& order,
    Step& step) {
  for (auto it = order.rbegin(); it != order.rend(); ++it) {
    const auto& v = views[it->second];
    const std::string name = v.value("name", it->second);
    const bool matview = v.value("kind", "") == "materialized";
    std::string def = v.value("definition", "");
    // pg_get_viewdef ends the body with a semicolon; keeping it would produce
    // "... ; ;" and, with reloptions, put them after the terminator.
    while (!def.empty() && (def.back() == ';' || def.back() == '\n' ||
                            def.back() == ' ')) {
      def.pop_back();
    }

    std::string opts;
    const auto reloptions = v.value("reloptions", json::array());
    if (!reloptions.empty()) {
      std::vector<std::string> o;
      for (const auto& r : reloptions) o.push_back(r.get<std::string>());
      opts = " WITH (" + join(o, ", ") + ")";
    }
    step.sql.push_back(std::string("CREATE ") +
                       (matview ? "MATERIALIZED VIEW " : "VIEW ") + name +
                       opts + " AS " + def + ";");

    // The owner first: every GRANT below is recorded as granted BY the owner,
    // and restoring privileges before ownership records the wrong grantor.
    const auto owner = v.value("owner", "");
    if (!owner.empty()) {
      step.sql.push_back(std::string("ALTER ") +
                         (matview ? "MATERIALIZED VIEW " : "VIEW ") + name +
                         " OWNER TO " + quote_identifier(owner) + ";");
    }
    // A materialized view's indexes are dropped with it, and the unique one
    // among them is what REFRESH ... CONCURRENTLY requires -- so losing it
    // silently converts every future refresh into a blocking one.
    for (const auto& ix : v.value("indexes", json::array())) {
      step.sql.push_back(ix.get<std::string>() + ";");
    }
    const auto comment = v.value("comment", json());
    if (comment.is_string()) {
      step.sql.push_back(std::string("COMMENT ON ") +
                         (matview ? "MATERIALIZED VIEW " : "VIEW ") + name +
                         " IS " + quote_literal(comment.get<std::string>()) + ";");
    }
    // Bound to a local first. `v.value(...)` returns a TEMPORARY json, and
    // .items() holds a reference into it that dies at the end of the full
    // expression -- the fourth time this exact shape has appeared in this
    // project, and the only reason it is caught is -Wdangling-reference.
    const json column_comments = v.value("column_comments", json::object());
    for (const auto& [col, text] : column_comments.items()) {
      if (!text.is_string()) continue;
      step.sql.push_back("COMMENT ON COLUMN " + name + "." +
                         quote_identifier(col) + " IS " +
                         quote_literal(text.get<std::string>()) + ";");
    }
    for (const auto& acl : v.value("grants", json::array())) {
      for (const auto& g : grants_from_aclitem(acl.get<std::string>(), name)) {
        step.sql.push_back(g);
      }
    }
    for (const auto& cg : v.value("column_grants", json::array())) {
      const auto col = cg.value("column", "");
      for (const auto& acl : cg.value("acl", json::array())) {
        for (const auto& g :
             grants_from_aclitem(acl.get<std::string>(), name, col)) {
          step.sql.push_back(g);
        }
      }
    }
    // An INSTEAD OF trigger is how writes reach a view at all. Losing one does
    // not error on read, so it is found by an INSERT failing in production.
    for (const auto& tg : v.value("triggers", json::array())) {
      step.sql.push_back(tg.get<std::string>() + ";");
    }
  }
}

// Everything the rebuild cannot carry, said before it runs rather than found
// afterwards. Silence here would be the same failure as a hand rebuild.
inline void warn_about_rebuild(
    const json& views, const std::vector<std::pair<int, std::string>>& order,
    const std::string& qualified, Plan& plan) {
  std::vector<std::string> names, matviews;
  for (const auto& [level, name] : order) {
    (void)level;
    names.push_back(name);
    if (views[name].value("kind", "") == "materialized") matviews.push_back(name);
  }
  plan.warnings.push_back(
      "changing " + qualified + " rebuilds " + std::to_string(names.size()) +
      " dependent view(s): " + join(names, ", ") +
      ". They are dropped and recreated in one transaction, so no reader sees "
      "them missing -- but the table holds AccessExclusiveLock for the whole "
      "of it, including any rewrite.");
  if (!matviews.empty()) {
    plan.warnings.push_back(
        "materialized view(s) " + join(matviews, ", ") +
        " are rebuilt WITH DATA, so the transaction also re-runs their queries "
        "in full. On a large one that is the dominant cost of this migration, "
        "and it is paid while the lock is held.");
  }
}

}  // namespace detail

// --- logical replication, and the long tail --------------------------------
//
// Measured (spike S21, 18.6):
//
//   CREATE PUBLICATION                       runs inside a transaction
//   CREATE SUBSCRIPTION (create_slot = true) ERROR: cannot be executed inside
//                                            a transaction block
//   CREATE SUBSCRIPTION WITH (connect=false) runs, and warns the subscription
//                                            is not connected
//   pg_subscription.subconninfo              stores the password IN THE CLEAR
//
// The last one shapes the whole kind. This tool stores every statement it runs
// verbatim in laswell.step.sql -- that is the ledger's point -- so a password
// in the spec would be in the signed specification, in git and in the ledger.
// It is refused at parse time rather than redacted, because a redacted ledger
// entry would no longer be what ran, and that is the one property this tool
// will not trade.
inline void plan_replication(const Intent& in, const Observations& obs,
                             Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};
  step.txn_class = TxnClass::kRequired;
  (void)obs;
  const auto name = detail::quote_identifier(in.body.value("name", ""));

  auto tables_clause = [&](const char* key) {
    std::vector<std::string> ts;
    for (const auto& t : in.body.value(key, json::array())) {
      // Each entry is "schema.table" in a publication's table list, so it needs
      // the same two-part quoting a relation gets anywhere else.
      ts.push_back(detail::quote_qualified(t.get<std::string>()));
    }
    return detail::join(ts, ", ");
  };

  switch (in.kind) {
    case IntentKind::kCreatePublication: {
      std::string sql = "CREATE PUBLICATION " + name;
      if (in.body.value("all_tables", false)) {
        sql += " FOR ALL TABLES";
      } else if (in.body.contains("tables")) {
        sql += " FOR TABLE " + tables_clause("tables");
      }
      // One WITH, carrying whichever options were asked for. Measured on 15.19
      // and 18.6: publish and publish_via_partition_root sit in the same
      // clause, and both are accepted from 15 -- the floor this tool supports
      // -- so neither needs a version gate.
      std::vector<std::string> options;
      if (in.body.contains("operations")) {
        std::vector<std::string> ops;
        for (const auto& o : in.body["operations"]) ops.push_back(o.get<std::string>());
        options.push_back("publish = '" + detail::join(ops, ", ") + "'");
      }
      if (in.body.contains("publish_via_partition_root")) {
        options.push_back(
            std::string("publish_via_partition_root = ") +
            (in.body["publish_via_partition_root"].get<bool>() ? "true" : "false"));
      }
      if (!options.empty()) sql += " WITH (" + detail::join(options, ", ") + ")";
      step.sql.push_back(sql + ";");
      step.lock = "ShareUpdateExclusiveLock on each published table";
      step.why = "measured: a publication is created inside a transaction like "
                 "any other catalog change";
      plan.warnings.push_back(
          "a publication only decides what is SENT. Every table in it must have "
          "a replica identity a subscriber can match rows by -- the default is "
          "the primary key, and a table without one replicates INSERTs and then "
          "fails on the first UPDATE or DELETE. set_replica_identity is the "
          "intent that fixes that, and nothing here checks it.");
      if (in.body.value("all_tables", false)) {
        plan.warnings.push_back(
            "FOR ALL TABLES includes tables created later, which is usually "
            "what is wanted and means every future migration adds to what this "
            "publication sends -- including tables nobody intended to "
            "replicate.");
      }
      if (in.body.value("publish_via_partition_root", false)) {
        plan.warnings.push_back(
            "publish_via_partition_root is on, so a change to a partition is "
            "published as a change to the ROOT table. That is what lets the "
            "subscriber be an ordinary table, or be partitioned differently -- "
            "a publisher keeping a rolling window and a subscriber keeping full "
            "history is the ordinary case for it. Two consequences worth "
            "knowing: the subscriber must have a table named after the ROOT "
            "and not after the partitions, and detaching a partition on this "
            "side does not remove its rows from the subscriber, because the "
            "detach publishes nothing.");
      } else if (in.body.contains("tables")) {
        plan.warnings.push_back(
            "publish_via_partition_root is not set, so it is false -- "
            "PostgreSQL's default. If any table above is PARTITIONED, its leaf "
            "partitions are what replicate, and the subscriber needs a "
            "partition of each matching name or the change has nowhere to land. "
            "Set it true to publish as the root instead.");
      }
      return;
    }

    case IntentKind::kAlterPublication: {
      std::vector<std::string> sql;
      if (in.body.contains("add_tables")) {
        sql.push_back("ALTER PUBLICATION " + name + " ADD TABLE " +
                      tables_clause("add_tables") + ";");
      }
      if (in.body.contains("drop_tables")) {
        sql.push_back("ALTER PUBLICATION " + name + " DROP TABLE " +
                      tables_clause("drop_tables") + ";");
      }
      std::vector<std::string> options;
      if (in.body.contains("operations")) {
        std::vector<std::string> ops;
        for (const auto& o : in.body["operations"]) ops.push_back(o.get<std::string>());
        options.push_back("publish = '" + detail::join(ops, ", ") + "'");
      }
      if (in.body.contains("publish_via_partition_root")) {
        options.push_back(
            std::string("publish_via_partition_root = ") +
            (in.body["publish_via_partition_root"].get<bool>() ? "true" : "false"));
      }
      if (!options.empty()) {
        sql.push_back("ALTER PUBLICATION " + name + " SET (" +
                      detail::join(options, ", ") + ");");
      }
      if (in.body.contains("publish_via_partition_root")) {
        plan.warnings.push_back(
            "changing publish_via_partition_root changes WHICH TABLE NAME the "
            "subscriber sees, so an existing subscription starts looking for a "
            "different table: as the root when this is turned on, as the leaf "
            "partitions when it is turned off. Neither side errors until a row "
            "has nowhere to land.");
      }
      step.sql = std::move(sql);
      step.lock = "ShareUpdateExclusiveLock on each table added or removed";
      step.why = "catalog-only on this server";
      plan.warnings.push_back(
          "a subscriber does not pick up a publication change by itself: it "
          "needs ALTER SUBSCRIPTION ... REFRESH PUBLICATION, run THERE. Until "
          "that happens the two sides disagree about what is replicated, with "
          "no error on either.");
      return;
    }

    case IntentKind::kDropPublication:
      step.sql.push_back("DROP PUBLICATION " + name + ";");
      // Measured on 18.6: dropping a publication locks none of its tables.
      step.lock = "none on the published tables";
      step.why = "the publication stops sending at commit";
      plan.warnings.push_back(
          "any subscriber to this publication stops receiving changes and does "
          "NOT error -- it simply falls behind, silently and permanently, until "
          "someone looks at the subscriber.");
      return;

    case IntentKind::kCreateSubscription: {
      const bool connect = in.body.value("connect", true);
      // The credential is deliberately not in the spec -- see spec.h, where a
      // password is refused rather than redacted. That leaves an out-of-band
      // step, so it is RECORDED as one rather than left as advice: a skill can
      // provision the service file, or open a ticket, or send the mail, and
      // check afterwards whether it worked.
      const auto conn = in.body.value("connection", "");
      const bool by_service = conn.find("service=") != std::string::npos;
      detail::require_out_of_band(
          plan, "credential", in.body.value("name", ""),
          "this server, as the postgres OS user",
          by_service
              ? "the connection service named in \"" + conn +
                    "\" must exist in pg_service.conf with a password for the "
                    "publisher"
              : "the role in \"" + conn +
                    "\" must have a password in ~/.pgpass on this host, or the "
                    "subscription cannot connect -- pg_laswell will not carry "
                    "the credential, because everything it runs is stored "
                    "verbatim in the ledger",
          "SELECT srsubstate FROM pg_subscription_rel, or check that "
          "pg_stat_subscription reports a worker for this subscription",
          /*blocking=*/connect);
      std::vector<std::string> pubs;
      for (const auto& p : in.body.value("publications", json::array())) {
        pubs.push_back(detail::quote_identifier(p.get<std::string>()));
      }
      std::vector<std::string> opts;
      if (!connect) opts.push_back("connect = false");
      if (in.body.contains("enabled")) {
        opts.push_back(std::string("enabled = ") +
                       (in.body.value("enabled", true) ? "true" : "false"));
      }
      if (in.body.contains("slot_name")) {
        opts.push_back("slot_name = " +
                       detail::quote_literal(in.body.value("slot_name", "")));
      }
      step.sql.push_back(
          "CREATE SUBSCRIPTION " + name + " CONNECTION " +
          detail::quote_literal(in.body.value("connection", "")) +
          " PUBLICATION " + detail::join(pubs, ", ") +
          (opts.empty() ? "" : " WITH (" + detail::join(opts, ", ") + ")") + ";");
      if (connect) {
        // Measured: it cannot run inside a transaction block. Same shape as
        // CREATE INDEX CONCURRENTLY and DETACH ... CONCURRENTLY.
        step.txn_class = TxnClass::kForbidden;
        step.own_transaction = true;
        step.lock = "no lock here; it connects to the publisher and creates a "
                    "replication slot THERE";
        step.why =
            "measured on 18.6: CREATE SUBSCRIPTION with create_slot cannot run "
            "inside a transaction block, so this step owns its own and cannot "
            "be rolled back with its neighbours";
        plan.warnings.push_back(
            "this connects to the publisher and creates a replication slot on "
            "IT. The slot then holds WAL on the publisher until this "
            "subscription consumes it -- an inactive slot is the most common "
            "cause of a publisher filling its disk, and nothing on this server "
            "will report it. pg_licht replicationSlots, pointed at the "
            "publisher, is the reading that would.");
        detail::require_out_of_band(
            plan, "monitor", in.body.value("name", ""), "the publisher",
            "the replication slot this creates must be consumed or dropped; "
            "while it exists and is inactive the publisher retains every WAL "
            "segment it has not sent",
            "pg_licht replicationSlots against the publisher, or SELECT "
            "slot_name, active, pg_size_pretty(pg_wal_lsn_diff("
            "pg_current_wal_lsn(), restart_lsn)) FROM pg_replication_slots",
            /*blocking=*/false);
      } else {
        step.lock = "no lock; nothing is contacted";
        step.why =
            "connect = false creates the catalog entry only, so it runs inside "
            "a transaction -- measured, the connecting form does not";
        plan.warnings.push_back(
            "connect = false leaves the subscription NOT connected: the "
            "replication slot must be created on the publisher by hand, then "
            "the subscription enabled and refreshed. PostgreSQL says so as a "
            "NOTICE, which is easy to miss in a migration log.");
      }
      return;
    }

    case IntentKind::kAlterSubscription: {
      std::vector<std::string> sql;
      if (in.body.contains("connection")) {
        sql.push_back("ALTER SUBSCRIPTION " + name + " CONNECTION " +
                      detail::quote_literal(in.body.value("connection", "")) + ";");
      }
      if (in.body.contains("publications")) {
        std::vector<std::string> pubs;
        for (const auto& p : in.body["publications"]) {
          pubs.push_back(detail::quote_identifier(p.get<std::string>()));
        }
        sql.push_back("ALTER SUBSCRIPTION " + name + " SET PUBLICATION " +
                      detail::join(pubs, ", ") + ";");
      }
      if (in.body.value("refresh", false)) {
        sql.push_back("ALTER SUBSCRIPTION " + name + " REFRESH PUBLICATION;");
      }
      if (in.body.contains("enabled")) {
        sql.push_back("ALTER SUBSCRIPTION " + name +
                      (in.body.value("enabled", true) ? " ENABLE;" : " DISABLE;"));
      }
      step.sql = std::move(sql);
      step.lock = "no table lock";
      step.why = "altering a subscription changes what this server asks for";
      if (in.body.contains("enabled") && !in.body.value("enabled", true)) {
        plan.warnings.push_back(
            "disabling a subscription does NOT drop its replication slot, so "
            "the publisher keeps every WAL segment this subscription has not "
            "consumed -- indefinitely, until it is enabled again or the slot is "
            "dropped there. That is a disk-full on the publisher, caused from "
            "here.");
      }
      return;
    }

    case IntentKind::kDropSubscription:
      step.sql.push_back("DROP SUBSCRIPTION " + name + ";");
      step.txn_class = TxnClass::kForbidden;
      step.own_transaction = true;
      step.lock = "no table lock; it contacts the publisher to drop the slot";
      step.why =
          "dropping a subscription that still has a slot must contact the "
          "publisher to remove it, which cannot happen inside a transaction "
          "block";
      plan.warnings.push_back(
          "if the publisher is unreachable this fails, and the fix is to "
          "disable the subscription, SET (slot_name = NONE), then drop -- which "
          "leaves the slot ORPHANED on the publisher, still holding WAL. That "
          "is a deliberate choice with a cost, not a workaround, and it has to "
          "be made on the publisher afterwards.");
      return;

    default: break;
  }
}

// The remaining one-offs. None has a lock to weigh or a scan to avoid; each is
// here because a repository that cannot express it describes a database that
// does not exist, and each carries what its statement does not say.
inline void plan_final_kinds(const Intent& in, const Observations& obs,
                             Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};
  step.txn_class = TxnClass::kRequired;

  const auto ot = in.body.value("object_type", "");
  const auto schema = in.body.value("schema", "");
  const auto name = in.body.value("name", "");

  switch (in.kind) {
    case IntentKind::kAlterObject: {
      const std::string target = schema.empty() ? name : schema + "." + name;
      std::vector<std::string> sql;
      if (in.body.contains("to")) {
        sql.push_back("ALTER " + ot + " " + target + " RENAME TO " +
                      detail::quote_identifier(in.body.value("to", "")) + ";");
      }
      if (in.body.contains("owner")) {
        sql.push_back("ALTER " + ot + " " + target + " OWNER TO " +
                      detail::quote_identifier(in.body.value("owner", "")) + ";");
      }
      if (in.body.contains("set_schema")) {
        sql.push_back("ALTER " + ot + " " + target + " SET SCHEMA " +
                      detail::quote_identifier(in.body.value("set_schema", "")) + ";");
      }
      step.sql = std::move(sql);
      step.lock = "AccessExclusiveLock on the object";
      step.why = "catalog-only";
      return;
    }

    case IntentKind::kCreateTableAs: {
      const auto qualified = in.qualified_table();
      const auto sql_rel = detail::quote_qualified(qualified);
      const auto& t = obs.table(qualified);
      if (t.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = qualified + " already exists";
        return;
      }
      const bool with_data = in.body.value("with_data", true);
      step.sql.push_back(std::string("CREATE ") +
                         (in.body.value("unlogged", false) ? "UNLOGGED " : "") +
                         "TABLE " + sql_rel + " AS " +
                         in.body.value("definition", "") +
                         (with_data ? " WITH DATA;" : " WITH NO DATA;"));
      step.sql.push_back("COMMENT ON TABLE " + sql_rel + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
      step.own_transaction = with_data;
      step.lock = with_data
          ? "AccessShareLock on every relation the query reads, for as long as "
            "the query takes"
          : "no lock beyond the catalog";
      step.why = with_data
          ? "the query runs in full at creation, so this costs whatever it "
            "costs and holds read locks throughout"
          : "WITH NO DATA creates the shape and nothing else";
      plan.warnings.push_back(
          "CREATE TABLE AS copies the query's result and its column types, and "
          "nothing else: no primary key, no indexes, no constraints, no "
          "defaults, no identity. " + qualified +
          " is a heap of rows until later intents give it a shape.");
      return;
    }

    case IntentKind::kImportForeignSchema: {
      std::string sql = "IMPORT FOREIGN SCHEMA " +
                        detail::quote_identifier(in.body.value("remote_schema", ""));
      if (in.body.contains("limit_to")) {
        std::vector<std::string> ts;
        for (const auto& t : in.body["limit_to"]) ts.push_back(t.get<std::string>());
        sql += " LIMIT TO (" + detail::join(ts, ", ") + ")";
      } else if (in.body.contains("except")) {
        std::vector<std::string> ts;
        for (const auto& t : in.body["except"]) ts.push_back(t.get<std::string>());
        sql += " EXCEPT (" + detail::join(ts, ", ") + ")";
      }
      sql += " FROM SERVER " + detail::quote_identifier(in.body.value("server", "")) +
             " INTO " + detail::quote_identifier(schema) + ";";
      step.sql.push_back(sql);
      step.own_transaction = true;
      step.lock = "no lock here; it queries the REMOTE server's catalog";
      step.why = "importing contacts the foreign server and creates one foreign "
                 "table per remote table it finds";
      detail::require_out_of_band(
          plan, "reachability", in.body.value("server", ""),
          "the foreign server",
          "the foreign server must be reachable with valid credentials when "
          "this runs, and the remote schema must contain what the spec assumes "
          "-- neither is visible to pg_laswell before it starts",
          "SELECT 1 FROM information_schema.foreign_tables WHERE "
          "foreign_table_schema = " +
              detail::quote_literal(in.body.value("schema", "")),
          /*blocking=*/true);
      plan.warnings.push_back(
          "what this creates depends on the REMOTE schema at the moment it "
          "runs, so the same signed spec produces different objects on "
          "different days. That is the one place in this repository where the "
          "outcome is not determined by the spec, and the ledger will record "
          "the statement rather than the tables it made. Prefer explicit "
          "create_object FOREIGN TABLE intents where the set matters.");
      return;
    }

    case IntentKind::kSecurityLabel: {
      const std::string target = schema.empty() ? name : schema + "." + name;
      const bool removing = !in.body.contains("label");
      step.sql.push_back(
          "SECURITY LABEL FOR " +
          detail::quote_literal(in.body.value("provider", "")) + " ON " + ot +
          " " + target + " IS " +
          (removing ? "NULL" : detail::quote_literal(in.body.value("label", ""))) + ";");
      // The same path as COMMENT, which was measured (see set_comment). Not
      // measured itself: the lab has no label provider loaded.
      step.lock = "ShareUpdateExclusiveLock on a relation; none that blocks "
                  "on other objects";
      step.why = "a security label is metadata this server stores and does not "
                 "interpret";
      plan.warnings.push_back(
          "a security label means nothing without a label provider loaded to "
          "enforce it -- typically an extension such as sepgsql. If none is "
          "loaded the statement fails; if one is, the label changes what that "
          "provider permits, which is not visible in the catalog.");
      return;
    }

    case IntentKind::kAlterDefaultPrivileges: {
      const bool granting = in.body.value("grant", true);
      std::vector<std::string> privs, roles;
      for (const auto& p : in.body.value("privileges", json::array())) {
        privs.push_back(p.get<std::string>());
      }
      for (const auto& r : in.body.value(granting ? "to" : "from", json::array())) {
        const auto rn = r.get<std::string>();
        roles.push_back(rn == "PUBLIC" ? "PUBLIC" : detail::quote_identifier(rn));
      }
      std::string sql = "ALTER DEFAULT PRIVILEGES";
      if (in.body.contains("for_role")) {
        sql += " FOR ROLE " +
               detail::quote_identifier(in.body.value("for_role", ""));
      }
      if (!schema.empty()) sql += " IN SCHEMA " + detail::quote_identifier(schema);
      sql += std::string(granting ? " GRANT " : " REVOKE ") +
             detail::join(privs, ", ") + " ON " + ot +
             (granting ? " TO " : " FROM ") + detail::join(roles, ", ") + ";";
      step.sql.push_back(sql);
      step.lock = "no lock on any table";
      step.why = "this governs objects created LATER and changes nothing that "
                 "exists now";
      plan.warnings.push_back(
          "default privileges apply only to objects created by the role they "
          "are recorded FOR -- by default the role running this statement, not "
          "every role. A table created later by a different role gets nothing "
          "from this, which is the single most common way an ALTER DEFAULT "
          "PRIVILEGES appears not to work. Name for_role deliberately.");
      plan.warnings.push_back(
          "nothing that already exists is changed. Objects created before this "
          "commits keep whatever privileges they have -- a grant intent is what "
          "fixes those.");
      return;
    }

    default: break;
  }
}

// The long tail: object types whose only decisions are existence and what
// depends on them. Two kinds rather than forty, and they still refuse a drop
// that something depends on -- which is the safeguard, not the statement.
inline void plan_generic_object(const Intent& in, const Observations& obs,
                                Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};
  step.txn_class = TxnClass::kRequired;
  (void)obs;

  const auto ot = in.body.value("object_type", "");
  const auto schema = in.body.value("schema", "");
  const auto raw_name = in.body.value("name", "");
  // Some of these name themselves in ways an identifier quote would break --
  // an operator is "+(int,int)", a cast is "(int AS text)" -- so the name is
  // taken as written. It is inside a signed specification, which is the same
  // trust boundary the definition below sits behind.
  const auto name = schema.empty() ? raw_name : schema + "." + raw_name;

  if (in.kind == IntentKind::kCreateObject) {
    step.sql.push_back("CREATE " + ot + " " + name + " " +
                       in.body.value("definition", "") + ";");
    if (in.body.contains("comment")) {
      step.sql.push_back("COMMENT ON " + ot + " " + name + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
    }
    step.lock = "no lock on any existing object";
    step.why = ot +
        " has no planning decision beyond whether it is already there: no "
        "lock to weigh, no scan to avoid, no rewrite to predict. It is here so "
        "the repository can express it, not because there is a choice to make";
  } else {
    step.sql.push_back("DROP " + ot + " " + name + ";");
    step.lock = "AccessExclusiveLock on the object";
    step.why = "dropping " + ot + " " + name;
    plan.warnings.push_back(
        "pg_laswell does not read dependants for " + ot +
        " as it does for a type, function or sequence, so this drop is not "
        "pre-checked: PostgreSQL will refuse it if something depends on it, at "
        "execution rather than at plan time. No CASCADE is emitted either way.");
  }
}

// --- materialized views, extended statistics, rules ------------------------
inline void plan_relation_extras(const Intent& in, const Observations& obs,
                                 Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};
  step.txn_class = TxnClass::kRequired;

  const auto schema = in.body.value("schema", "");
  const auto name = in.body.value("name", "");
  const auto qualified_obj = schema + "." + name;
  const auto qualified_tbl = in.qualified_table();
  const auto sql_rel_tbl = detail::quote_qualified(qualified_tbl);

  switch (in.kind) {
    case IntentKind::kCreateMaterializedView: {
      const auto& t = obs.table(qualified_obj);
      if (t.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = qualified_obj + " already exists";
        plan.warnings.push_back(
            qualified_obj +
            " already exists, so this is reported satisfied WITHOUT comparing "
            "its query to the spec. replace_view is the intent that changes an "
            "existing one, and it says what a matview rebuild costs.");
        return;
      }
      const bool with_data = in.body.value("with_data", true);
      step.sql.push_back("CREATE MATERIALIZED VIEW " + qualified_obj + " AS " +
                         in.body.value("definition", "") +
                         (with_data ? " WITH DATA;" : " WITH NO DATA;"));
      step.sql.push_back("COMMENT ON MATERIALIZED VIEW " + qualified_obj + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
      step.own_transaction = with_data;
      step.lock = with_data
          ? "AccessShareLock on every relation the query reads, for as long as "
            "it takes to run"
          : "no lock beyond the catalog -- nothing is read";
      step.why = with_data
          ? "WITH DATA runs the query in full at creation, so this step costs "
            "whatever that query costs and holds read locks throughout"
          : "WITH NO DATA creates the definition and nothing else, so it is "
            "instant";
      if (!with_data) {
        plan.warnings.push_back(
            qualified_obj +
            " is created WITH NO DATA, so it is unreadable until REFRESH -- a "
            "query against it fails outright rather than returning nothing. "
            "REFRESH is maintenance and not a migration this tool runs, so "
            "something else must do it before anything reads the view.");
      }
      plan.warnings.push_back(
          "a materialized view does not track its sources: " + qualified_obj +
          " is a snapshot, and it is stale from the moment the next write lands "
          "until something refreshes it. Nothing in the database will say so.");
      return;
    }

    case IntentKind::kCreateStatistics: {
      const auto& t = obs.table(qualified_tbl);
      if (!t.value("exists", false)) {
        step.action = Action::kConflict;
        step.why = qualified_tbl + " does not exist";
        plan.conflicts.push_back(step.why);
        return;
      }
      std::vector<std::string> cols;
      for (const auto& c : in.body.value("columns", json::array())) {
        cols.push_back(detail::quote_identifier(c.get<std::string>()));
      }
      const json columns = t.value("columns", json::object());
      for (const auto& c : in.body.value("columns", json::array())) {
        if (!columns.contains(c.get<std::string>())) {
          step.action = Action::kConflict;
          step.why = qualified_tbl + "." + c.get<std::string>() + " does not exist";
          plan.conflicts.push_back(step.why);
          return;
        }
      }
      std::string kinds;
      if (in.body.contains("kinds")) {
        std::vector<std::string> ks;
        for (const auto& k : in.body["kinds"]) ks.push_back(k.get<std::string>());
        kinds = " (" + detail::join(ks, ", ") + ")";
      }
      step.sql.push_back("CREATE STATISTICS " + detail::quote_qualified(qualified_obj) + kinds + " ON " +
                         detail::join(cols, ", ") + " FROM " + sql_rel_tbl + ";");
      if (in.body.contains("comment")) {
        step.sql.push_back("COMMENT ON STATISTICS " + qualified_obj + " IS " +
                           detail::quote_literal(in.body.value("comment", "")) + ";");
      }
      step.lock = "ShareUpdateExclusiveLock on " + qualified_tbl +
                  " -- does NOT block reads or writes";
      step.why =
          "creating extended statistics records what to collect; it collects "
          "nothing now and scans nothing";
      plan.warnings.push_back(
          "extended statistics do nothing until the table is ANALYZEd -- until "
          "then the planner's estimates are exactly what they were. ANALYZE is "
          "maintenance and not something this tool schedules, so a plan that "
          "depends on the new estimates should not assume they exist yet.");
      return;
    }

    case IntentKind::kCreateRule: {
      const auto& t = obs.table(qualified_tbl);
      if (!t.value("exists", false)) {
        step.action = Action::kConflict;
        step.why = qualified_tbl + " does not exist";
        plan.conflicts.push_back(step.why);
        return;
      }
      const auto event = in.body.value("event", "");
      std::string sql = "CREATE RULE " + detail::quote_identifier(name) +
                        " AS ON " + event + " TO " + sql_rel_tbl;
      if (in.body.contains("where")) sql += " WHERE " + in.body.value("where", "");
      // NOTHING is not a command and must not be parenthesised: the
      // parentheses in DO [INSTEAD] (...) are for a command LIST, so
      // "DO INSTEAD (NOTHING)" is a syntax error. Found by the conformance
      // suite, which is the only test that runs what the planner emits.
      auto action = in.body.value("action", "");
      std::string upper = action;
      for (auto& c : upper) c = static_cast<char>(std::toupper(c));
      while (!upper.empty() && upper.back() == ' ') upper.pop_back();
      sql += " DO " + std::string(in.body.value("instead", false) ? "INSTEAD " : "") +
             (upper == "NOTHING" ? "NOTHING" : "(" + action + ")") + ";";
      step.sql.push_back(sql);
      step.lock = "AccessExclusiveLock on " + qualified_tbl;
      step.why = "a rule rewrites queries at parse time, so it is a catalog "
                 "change with no scan";
      // Rules deserve the strongest warning in the tool after RLS: they change
      // what a statement MEANS, invisibly, for everyone.
      plan.warnings.push_back(
          "a rule REWRITES matching queries before they run, for every session "
          "and with nothing in the query text to say so. An " + event +
          " against " + qualified_tbl +
          " will no longer do what it appears to do. Rules interact badly with "
          "RETURNING, with statement-level counts and with triggers, and the "
          "PostgreSQL documentation itself recommends a trigger instead for "
          "everything except a view's _RETURN rule. Consider create_trigger.");
      if (in.body.value("instead", false)) {
        plan.warnings.push_back(
            "DO INSTEAD means the original statement does not run at all. A "
            "caller's INSERT reports success having inserted nothing, unless "
            "the rule's own action happens to do it.");
      }
      return;
    }

    case IntentKind::kDropRule: {
      step.sql.push_back("DROP RULE " + detail::quote_identifier(name) + " ON " +
                         sql_rel_tbl + ";");
      step.lock = "AccessExclusiveLock on " + qualified_tbl;
      step.why = "dropping a rule restores what the statements it matched "
                 "actually mean";
      return;
    }

    case IntentKind::kDropStatistics: {
      step.sql.push_back("DROP STATISTICS " + qualified_obj + ";");
      step.lock = "AccessExclusiveLock on the statistics object";
      step.why = "the planner's estimates revert to per-column ones at the next "
                 "plan, which may change query plans immediately";
      return;
    }

    default: break;
  }
}

// --- identity, generated columns, storage and physical layout --------------
//
// Measured by relfilenode on 300 000 rows (spike S20, 18.6). Three of these
// rewrite the table and the rest are catalog-only, and predicting that is the
// entire job of this batch:
//
//   SET UNLOGGED / SET LOGGED       REWRITE -- and SET LOGGED writes the whole
//                                   table to WAL as it goes
//   ALTER COLUMN SET EXPRESSION     REWRITE
//   identity add/drop, DROP EXPRESSION, SET STATISTICS / STORAGE /
//   COMPRESSION, storage parameters, REPLICA IDENTITY   no rewrite
inline void plan_physical(const Intent& in, const Observations& obs, Plan& plan,
                          std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto column = in.body.value("column", "");
  // What a rewrite copies and a move needs free: the data, wherever it is.
  const long long size = detail::table_data(obs, qualified, in).bytes;

  auto emit = [&](std::vector<std::string> sql, const std::string& lock,
                  const std::string& why, bool own = false) {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kRequired;
    s.sql = std::move(sql);
    s.lock = lock;
    s.why = why;
    s.own_transaction = own;
    out.push_back(std::move(s));
  };
  auto refuse = [&](const std::string& why, const std::string& detail) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(detail);
    out.push_back(std::move(s));
  };

  if (!t.value("exists", false)) {
    refuse(qualified + " does not exist", qualified + " does not exist");
    return;
  }
  const json columns = t.value("columns", json::object());
  if (!column.empty() && !columns.contains(column)) {
    refuse(qualified + "." + column + " does not exist",
           qualified + "." + column + " does not exist");
    return;
  }

  switch (in.kind) {
    case IntentKind::kSetIdentity: {
      const bool adding = in.body.contains("identity");
      if (adding) {
        // Measured: PostgreSQL refuses outright unless the column is already
        // NOT NULL -- "must be declared NOT NULL before identity can be added".
        // The set_not_null recipe does that scan under a lock the application
        // survives, so it is run first rather than letting the author discover
        // the prerequisite from an error.
        if (!columns[column].value("not_null", false)) {
          Intent nn;
          nn.kind = IntentKind::kSetNotNull;
          nn.kind_name = "set_not_null";
          nn.ordinal = in.ordinal;
          nn.body = json{{"schema", in.body.value("schema", "")},
                         {"table", in.body.value("table", "")},
                         {"column", column}};
          plan_set_not_null(nn, obs, plan, out);
          plan.warnings.push_back(
              qualified + "." + column +
              " must be NOT NULL before an identity can be added -- measured, "
              "PostgreSQL refuses otherwise. The plan runs the NOT VALID check "
              "recipe first, which does that scan under "
              "ShareUpdateExclusiveLock instead of blocking the table.");
        }
        emit({"ALTER TABLE " + sql_rel + " ALTER COLUMN " +
              detail::quote_identifier(column) + " ADD GENERATED " +
              in.body.value("identity", "") + " AS IDENTITY;"},
             "AccessExclusiveLock on " + qualified + ", but no rewrite",
             "measured: relfilenode unchanged, so this is catalog-only plus a "
             "sequence, whatever the table's size",
             /*own=*/true);
        if (in.body.value("identity", "") == "BY DEFAULT") {
          plan.warnings.push_back(
              "BY DEFAULT lets a caller supply the value, so inserts that pass "
              "one do not advance the sequence -- which is how a sequence ends "
              "up behind its column and every later insert collides. ALWAYS "
              "refuses such a value.");
        }
        // A new identity starts at 1 regardless of what is already there.
        plan.warnings.push_back(
            "the identity sequence starts from 1, not from the largest value "
            "already in " + qualified + "." + column +
            ". If the column holds data, follow this with an alter_sequence "
            "restart above the maximum, or the first insert collides.");
      } else {
        emit({"ALTER TABLE " + sql_rel + " ALTER COLUMN " +
              detail::quote_identifier(column) + " DROP IDENTITY;"},
             "AccessExclusiveLock on " + qualified + ", no rewrite",
             "measured: catalog-only. The backing sequence goes with it");
      }
      return;
    }

    case IntentKind::kDropExpression:
      emit({"ALTER TABLE " + sql_rel + " ALTER COLUMN " +
            detail::quote_identifier(column) + " DROP EXPRESSION;"},
           "AccessExclusiveLock on " + qualified + ", no rewrite",
           "measured: catalog-only. The values already computed stay in the "
           "table and simply stop being maintained");
      plan.warnings.push_back(
          qualified + "." + column +
          " keeps the values it has but stops being recomputed, so it becomes "
          "an ordinary column that silently drifts from whatever it was derived "
          "from. Nothing will report the drift.");
      return;

    case IntentKind::kSetColumnOptions: {
      std::vector<std::string> sql;
      const std::string head = "ALTER TABLE " + sql_rel + " ALTER COLUMN " +
                               detail::quote_identifier(column) + " SET ";
      if (in.body.contains("statistics")) {
        sql.push_back(head + "STATISTICS " +
                      std::to_string(in.body.value("statistics", 100)) + ";");
      }
      if (in.body.contains("storage")) {
        sql.push_back(head + "STORAGE " + in.body.value("storage", "") + ";");
      }
      if (in.body.contains("compression")) {
        sql.push_back(head + "COMPRESSION " + in.body.value("compression", "") + ";");
      }
      // Measured on 18.6: SET STATISTICS takes ShareUpdateExclusiveLock, SET
      // STORAGE AccessExclusiveLock.
      const bool statistics_only =
          !in.body.contains("storage") && !in.body.contains("compression");
      emit(std::move(sql),
           std::string(statistics_only ? "ShareUpdateExclusiveLock"
                                       : "AccessExclusiveLock") +
               " on " + qualified + ", no rewrite",
           "measured: all three are catalog-only");
      if (in.body.contains("storage") || in.body.contains("compression")) {
        plan.warnings.push_back(
            "storage and compression apply to values written AFTER this "
            "commits. Everything already in " + qualified +
            " keeps its current representation indefinitely, so the setting "
            "and the table disagree until the rows are rewritten -- which "
            "nothing here does.");
      }
      if (in.body.contains("statistics")) {
        plan.warnings.push_back(
            "a new statistics target does nothing until the column is analysed. "
            "Run ANALYZE afterwards, outside this migration: it is maintenance, "
            "and not something this tool schedules.");
      }
      return;
    }

    case IntentKind::kSetTableOptions: {
      std::vector<std::string> sql;
      const json options = in.body.value("options", json::object());
      if (!options.empty()) {
        sql.push_back("ALTER TABLE " + sql_rel + " SET (" +
                      storage_parameters(options) + ");");
      }
      if (in.body.contains("reset")) {
        std::vector<std::string> names;
        for (const auto& r : in.body["reset"]) names.push_back(r.get<std::string>());
        sql.push_back("ALTER TABLE " + sql_rel + " RESET (" +
                      detail::join(names, ", ") + ");");
      }
      // Measured on 18.6 for fillfactor and autovacuum_enabled. PostgreSQL
      // takes the strongest lock any parameter named asks for, and a few ask
      // for AccessExclusiveLock.
      emit(std::move(sql),
           "ShareUpdateExclusiveLock on " + qualified +
               " for most parameters (PostgreSQL takes the strongest any named "
               "parameter asks for), no rewrite",
           "measured: setting a storage parameter such as fillfactor is "
           "catalog-only; it changes how FUTURE writes lay out pages and "
           "reorganises nothing already there");
      return;
    }

    case IntentKind::kSetLogged: {
      const bool logged = in.body.value("logged", true);
      emit({"ALTER TABLE " + sql_rel + (logged ? " SET LOGGED;" : " SET UNLOGGED;")},
           "AccessExclusiveLock on " + qualified + " for the whole rewrite",
           std::string("measured: this REWRITES the table -- relfilenode "
                       "changes in both directions -- so ") +
               detail::human_bytes(size) +
               " is copied under an exclusive lock" +
               (logged ? ", and every byte of it is written to WAL as it goes"
                       : ""),
           /*own=*/true);
      do_not_rehearse(out.back(), detail::kHeavyNotRehearsed, /*leaves_gap=*/false);
      if (!logged) {
        plan.warnings.push_back(
            "UNLOGGED means " + qualified +
            " is not written to WAL: it is not replicated to any standby, it is "
            "not in any physical backup taken from one, and its contents are "
            "TRUNCATED after a crash. That is a durability decision, not a "
            "performance setting.");
      } else {
        plan.warnings.push_back(
            "SET LOGGED writes the entire table to WAL as it rewrites it, so a "
            "replica must receive " + detail::human_bytes(size) +
            " of WAL and archiving must absorb it. On a large table that is "
            "the dominant cost, and it lands on the replication link rather "
            "than on this connection.");
      }
      return;
    }

    case IntentKind::kSetTablespace:
      emit({"ALTER TABLE " + sql_rel + " SET TABLESPACE " +
            detail::quote_identifier(in.body.value("tablespace", "")) + ";"},
           "AccessExclusiveLock on " + qualified + " for the whole move",
           "moving a table copies every page to the new location under an "
           "exclusive lock: " + detail::human_bytes(size) + " to write",
           /*own=*/true);
      do_not_rehearse(out.back(), detail::kHeavyNotRehearsed, /*leaves_gap=*/false);
      plan.warnings.push_back(
          "the move needs " + detail::human_bytes(size) +
          " free in the destination tablespace WHILE the source still holds "
          "it -- both at once, since the old files are removed only at commit. "
          "pg_laswell cannot see either filesystem's free space; that is a "
          "check to make before starting, not one it can make for you.");
      detail::require_out_of_band(
          plan, "capacity", in.body.value("tablespace", ""),
          "the database host's filesystem",
          "at least " + detail::human_bytes(size) +
              " must be free in the destination tablespace at the same time as "
              "the source still holds its copy",
          "df on the tablespace directory from pg_tablespace_location(), or "
          "pg_licht hostCapacity",
          /*blocking=*/true);
      return;

    case IntentKind::kSetAccessMethod:
      emit({"ALTER TABLE " + sql_rel + " SET ACCESS METHOD " +
            detail::quote_identifier(in.body.value("method", "")) + ";"},
           "AccessExclusiveLock on " + qualified + " for the whole rewrite",
           "changing access method rewrites the table in the new method's "
           "format: " + detail::human_bytes(size) + " under an exclusive lock",
           /*own=*/true);
      do_not_rehearse(out.back(), detail::kHeavyNotRehearsed, /*leaves_gap=*/false);
      plan.warnings.push_back(
          "measured only for a no-op change (heap to heap, which does not "
          "rewrite). A real change of access method does rewrite, and this plan "
          "assumes it will rather than claiming a measurement it does not have.");
      return;

    case IntentKind::kSetReplicaIdentity: {
      const auto form = in.body.value("identity", "DEFAULT");
      std::string sql = "ALTER TABLE " + sql_rel + " REPLICA IDENTITY " + form;
      if (form == "USING INDEX") {
        sql += " " + detail::quote_identifier(in.body.value("index", ""));
      }
      emit({sql + ";"}, "AccessExclusiveLock on " + qualified + ", no rewrite",
           "measured: catalog-only whatever the table's size");
      // This is the quietest dangerous change in the tool: nothing local
      // changes at all, and a subscriber starts behaving differently.
      if (form == "NOTHING") {
        plan.warnings.push_back(
            "REPLICA IDENTITY NOTHING means UPDATE and DELETE on " + qualified +
            " are replicated with no way to identify the row, so a logical "
            "subscriber cannot apply them -- it errors, or with "
            "publish_via_partition_root it silently diverges. Nothing on THIS "
            "server will report it.");
      } else if (form == "FULL") {
        plan.warnings.push_back(
            "REPLICA IDENTITY FULL puts every column of the old row into WAL "
            "for each UPDATE and DELETE, and a subscriber matches rows by "
            "scanning. It is correct and it is expensive on both sides, "
            "proportionally to the row's width.");
      } else {
        plan.warnings.push_back(
            "replica identity decides what logical replication can identify a "
            "row by. Changing it changes what subscribers receive, with no "
            "error and nothing visible on this server -- check the subscriber, "
            "not this database.");
      }
      return;
    }

    case IntentKind::kClusterOn: {
      const bool setting = in.body.contains("index");
      emit({"ALTER TABLE " + sql_rel +
            (setting ? " CLUSTER ON " +
                           detail::quote_identifier(in.body.value("index", "")) + ";"
                     : " SET WITHOUT CLUSTER;")},
           // Measured on 18.6, both forms.
           "ShareUpdateExclusiveLock on " + qualified + ", no rewrite",
           "this only RECORDS which index a future CLUSTER would use; it does "
           "not reorder anything now");
      if (setting) {
        plan.warnings.push_back(
            "CLUSTER ON reorders nothing by itself -- it marks the index for a "
            "later CLUSTER command, which is maintenance and is not a "
            "migration this tool runs. Nothing about " + qualified +
            "'s physical order changes at this commit.");
      }
      return;
    }

    default: break;
  }
}

// --- the ALTER forms for objects we can already create ---------------------
//
// Measured (spike S19, 18.6). One of these is a recipe and the rest are
// statements, and knowing which is the whole job:
//
//   ALTER DOMAIN ADD CONSTRAINT   37.377 ms on 1.5M values -- it SCANS
//   ... NOT VALID                  0.502 ms
//   ... VALIDATE afterwards       37.360 ms
//
// So alter_domain splits, exactly as add_check_constraint does. The blast
// radius is wider than a table constraint's: the scan covers every column of
// that type in every table, not one table, and grows with each new use of the
// domain.
//
//   ALTER POLICY                  AccessExclusiveLock, same as CREATE POLICY
//   ALTER COLUMN SET DEFAULT      relfilenode unchanged -- catalog-only
namespace detail {
// Defined below with the object planners; declared here because alter_function
// needs the same signature rendering drop_function does, and the two must not
// disagree about what identifies a function.
inline std::string function_signature(const Intent& in);
}  // namespace detail

inline void plan_alter_misc(const Intent& in, const Observations& obs,
                            Plan& plan, std::vector<Step>& out) {
  const auto schema = in.body.value("schema", "");
  const auto name = in.body.value("name", "");
  const auto qualified_obj = schema + "." + name;
  const auto qualified_tbl = in.qualified_table();
  const auto sql_rel_tbl = detail::quote_qualified(qualified_tbl);

  auto emit = [&](TxnClass klass, std::vector<std::string> sql,
                  const std::string& lock, const std::string& why, bool own) {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = klass;
    s.sql = std::move(sql);
    s.lock = lock;
    s.why = why;
    s.own_transaction = own;
    out.push_back(std::move(s));
  };
  auto verdict = [&](Action a, const std::string& why) {
    Step s;
    s.kind = in.kind_name;
    s.action = a;
    s.why = why;
    out.push_back(std::move(s));
  };
  auto refuse = [&](const std::string& why, const std::string& detail) {
    verdict(Action::kConflict, why);
    plan.conflicts.push_back(detail);
  };

  switch (in.kind) {
    case IntentKind::kAlterColumnDefault: {
      const auto& t = obs.table(qualified_tbl);
      const auto column = in.body.value("column", "");
      if (!t.value("exists", false)) {
        refuse(qualified_tbl + " does not exist", qualified_tbl + " does not exist");
        return;
      }
      const json columns = t.value("columns", json::object());
      if (!columns.contains(column)) {
        refuse(qualified_tbl + "." + column + " does not exist",
               qualified_tbl + "." + column + " does not exist");
        return;
      }
      const bool setting = in.body.contains("default");
      emit(TxnClass::kRequired,
           {"ALTER TABLE " + sql_rel_tbl + " ALTER COLUMN " +
            detail::quote_identifier(column) +
            (setting ? " SET DEFAULT " + in.body.value("default", "")
                     : " DROP DEFAULT") + ";"},
           "AccessExclusiveLock on " + qualified_tbl + ", but no scan and no rewrite",
           "measured on 18.6: relfilenode is unchanged, so this is catalog-only "
           "whatever the table's size",
           /*own=*/false);
      plan.warnings.push_back(
          "a default applies only to rows inserted AFTER this commits. Existing "
          "rows keep whatever they have, including nulls -- if they should carry "
          "the new value, that is a backfill intent, and it is not implied by "
          "this one.");
      return;
    }

    case IntentKind::kDropNotNull: {
      const auto& t = obs.table(qualified_tbl);
      const auto column = in.body.value("column", "");
      const json columns = t.value("columns", json::object());
      if (!t.value("exists", false) || !columns.contains(column)) {
        refuse(qualified_tbl + "." + column + " does not exist",
               qualified_tbl + "." + column + " does not exist");
        return;
      }
      if (!columns[column].value("not_null", false)) {
        verdict(Action::kSatisfied, qualified_tbl + "." + column + " is already nullable");
        return;
      }
      emit(TxnClass::kRequired,
           {"ALTER TABLE " + sql_rel_tbl + " ALTER COLUMN " +
            detail::quote_identifier(column) + " DROP NOT NULL;"},
           "AccessExclusiveLock on " + qualified_tbl + ", briefly and with no scan",
           "removing NOT NULL needs no verification -- there is nothing to check "
           "when the constraint is being relaxed",
           /*own=*/false);
      plan.warnings.push_back(
          "this widens what " + qualified_tbl + "." + column +
          " may contain, so it is a change to the DATA's shape and not only to "
          "what is enforced. Anything reading the column that has never had to "
          "handle a null now does.");
      return;
    }

    case IntentKind::kAlterSequence: {
      const auto& o = obs.object("sequence:" + qualified_obj);
      if (!o.value("exists", false)) {
        refuse("sequence " + qualified_obj + " does not exist",
               "sequence " + qualified_obj + " does not exist");
        return;
      }
      std::vector<std::string> sql;
      if (in.body.contains("to")) {
        sql.push_back("ALTER SEQUENCE " + qualified_obj + " RENAME TO " +
                      detail::quote_identifier(in.body.value("to", "")) + ";");
      }
      std::string alter;
      if (in.body.contains("increment")) {
        alter += " INCREMENT BY " + std::to_string(in.body.value("increment", 1));
      }
      if (in.body.contains("restart")) {
        alter += " RESTART WITH " + std::to_string(in.body.value("restart", 1));
      }
      if (in.body.contains("owned_by")) {
        alter += " OWNED BY " + in.body.value("owned_by", "");
      }
      if (!alter.empty()) sql.push_back("ALTER SEQUENCE " + qualified_obj + alter + ";");
      emit(TxnClass::kRequired, std::move(sql),
           // Measured on 18.6 (INCREMENT BY).
           "ShareRowExclusiveLock on the sequence",
           "altering a sequence touches no table", /*own=*/false);
      if (in.body.contains("restart")) {
        plan.warnings.push_back(
            "RESTART sets the sequence back without checking what is already in "
            "the column it feeds. If rows exist at or above " +
            std::to_string(in.body.value("restart", 1)) +
            ", the next inserts collide with them -- and only a unique "
            "constraint will notice.");
      }
      return;
    }

    case IntentKind::kAlterSchema: {
      const auto& o = obs.object("schema:" + schema);
      if (!o.value("exists", false)) {
        refuse("schema " + schema + " does not exist", "schema " + schema + " does not exist");
        return;
      }
      std::vector<std::string> sql;
      if (in.body.contains("to")) {
        sql.push_back("ALTER SCHEMA " + detail::quote_identifier(schema) +
                      " RENAME TO " +
                      detail::quote_identifier(in.body.value("to", "")) + ";");
      }
      if (in.body.contains("owner")) {
        sql.push_back("ALTER SCHEMA " + detail::quote_identifier(schema) +
                      " OWNER TO " +
                      detail::quote_identifier(in.body.value("owner", "")) + ";");
      }
      emit(TxnClass::kRequired, std::move(sql), "AccessExclusiveLock on the schema",
           "catalog-only", /*own=*/false);
      if (in.body.contains("to")) {
        plan.warnings.push_back(
            "renaming schema " + schema +
            " moves every object inside it. Nothing in the database breaks -- "
            "dependencies are held by OID -- but every application search_path, "
            "every qualified query and every grant written against the old name "
            "stops matching, and none of that is visible from here.");
      }
      return;
    }

    case IntentKind::kAlterExtension: {
      const auto ext = in.body.value("name", "");
      const auto& o = obs.object("extension:" + ext);
      if (!o.value("exists", false)) {
        refuse("extension " + ext + " is not installed",
               "extension " + ext + " is not installed, so there is nothing to "
               "alter. create_extension is the intent for installing it.");
        return;
      }
      std::vector<std::string> sql;
      if (in.body.contains("version")) {
        const auto want = in.body.value("version", "");
        if (o.value("version", "") == want) {
          verdict(Action::kSatisfied, ext + " is already at version " + want);
          return;
        }
        sql.push_back("ALTER EXTENSION " + detail::quote_identifier(ext) +
                      " UPDATE TO " + detail::quote_literal(want) + ";");
        plan.warnings.push_back(
            "updating extension " + ext + " from " + o.value("version", "?") +
            " to " + want +
            " runs the extension's own migration scripts. What they do is not "
            "visible to pg_laswell, is not in this plan, and is generally NOT "
            "reversible -- there is usually no downgrade script. The ledger "
            "will record that the update ran, not what it did.");
      }
      if (in.body.contains("schema")) {
        sql.push_back("ALTER EXTENSION " + detail::quote_identifier(ext) +
                      " SET SCHEMA " +
                      detail::quote_identifier(in.body.value("schema", "")) + ";");
      }
      emit(TxnClass::kRequired, std::move(sql),
           "AccessExclusiveLock on every object the extension owns",
           "an extension update rewrites its own objects", /*own=*/true);
      return;
    }

    case IntentKind::kAlterDomain: {
      const auto& o = obs.object("type:" + qualified_obj);
      if (!o.value("exists", false)) {
        refuse("domain " + qualified_obj + " does not exist",
               "domain " + qualified_obj + " does not exist");
        return;
      }
      if (o.value("type_kind", "") != "domain") {
        refuse(qualified_obj + " is not a domain",
               qualified_obj + " is a " + o.value("type_kind", "type") +
                   ", not a domain. alter_domain applies only to domains.");
        return;
      }
      if (in.body.contains("add_check")) {
        const auto cname = in.body.value("constraint_name", "");
        // The recipe, for the same measured reason add_check_constraint has
        // one -- and it matters more here: the scan covers every column of this
        // type in every table, so it grows with each use of the domain.
        emit(TxnClass::kRequired,
             {"ALTER DOMAIN " + qualified_obj + " ADD CONSTRAINT " +
              detail::quote_identifier(cname) + " CHECK (" +
              in.body.value("add_check", "") + ") NOT VALID;"},
             // Measured on 18.6: no lock on any table using the domain.
             "no lock on any table; NOT VALID means no scan",
             "step 1 of 2: measured on 18.6, adding the constraint NOT VALID "
             "took 0.5ms against 37ms for the same constraint validated -- and "
             "that 37ms was 1.5M values across two tables, growing with every "
             "column of this type anywhere in the database",
             /*own=*/true);
        emit(TxnClass::kRequired,
             {"ALTER DOMAIN " + qualified_obj + " VALIDATE CONSTRAINT " +
              detail::quote_identifier(cname) + ";"},
             // Measured on 18.6.
             "ShareLock on every table with a column of this type while it is "
             "scanned: reads continue, writes to those tables wait",
             "step 2 of 2: the scan happens here, in its own transaction, so "
             "step 1's lock is not held across it",
             /*own=*/true);
        do_not_rehearse(out.back(), detail::kScanNotRehearsed, /*leaves_gap=*/false);
        plan.warnings.push_back(
            "validating a domain constraint reads every column of type " +
            qualified_obj +
            " in every table that has one. Unlike a table constraint, the cost "
            "is not bounded by one table and pg_laswell cannot size it from "
            "here -- pg_licht listTableSizes over the tables using this domain "
            "is the reading that would.");
        return;
      }
      std::vector<std::string> sql;
      if (in.body.contains("drop_constraint")) {
        sql.push_back("ALTER DOMAIN " + qualified_obj + " DROP CONSTRAINT " +
                      detail::quote_identifier(in.body.value("drop_constraint", "")) + ";");
      }
      if (in.body.contains("not_null")) {
        sql.push_back("ALTER DOMAIN " + qualified_obj +
                      (in.body.value("not_null", false) ? " SET NOT NULL" : " DROP NOT NULL") + ";");
      }
      if (in.body.contains("default")) {
        sql.push_back("ALTER DOMAIN " + qualified_obj + " SET DEFAULT " +
                      in.body.value("default", "") + ";");
      }
      emit(TxnClass::kRequired, std::move(sql),
           // Measured on 18.6 for SET NOT NULL.
           in.body.value("not_null", false)
               ? "ShareLock on every table with a column of this type while it "
                 "is scanned: reads continue, writes to those tables wait"
               : "none on the tables using the domain",
           "a domain change reaches every column of that type", /*own=*/false);
      // SET NOT NULL scans every column of the type, writes waiting.
      if (in.body.value("not_null", false)) {
        do_not_rehearse(out.back(), detail::kHeavyNotRehearsed, /*leaves_gap=*/false);
      }
      if (in.body.value("not_null", false)) {
        plan.warnings.push_back(
            "SET NOT NULL on a domain scans every column of type " + qualified_obj +
            " and fails on the first null anywhere. There is no NOT VALID form "
            "for it, so the scan cannot be deferred the way a check can.");
      }
      return;
    }

    case IntentKind::kAlterFunction: {
      const auto& o = obs.object("function:" + qualified_obj);
      if (!o.value("exists", false)) {
        refuse("function " + qualified_obj + " does not exist",
               "function " + qualified_obj + " does not exist");
        return;
      }
      const auto signature = detail::function_signature(in);
      std::vector<std::string> sql;
      if (in.body.contains("to")) {
        sql.push_back("ALTER FUNCTION " + signature + " RENAME TO " +
                      detail::quote_identifier(in.body.value("to", "")) + ";");
      }
      if (in.body.contains("owner")) {
        sql.push_back("ALTER FUNCTION " + signature + " OWNER TO " +
                      detail::quote_identifier(in.body.value("owner", "")) + ";");
      }
      if (in.body.contains("search_path")) {
        sql.push_back("ALTER FUNCTION " + signature + " SET search_path = " +
                      in.body.value("search_path", "") + ";");
      }
      if (in.body.contains("volatility")) {
        sql.push_back("ALTER FUNCTION " + signature + " " +
                      in.body.value("volatility", "") + ";");
      }
      emit(TxnClass::kRequired, std::move(sql), "no lock on any table",
           "altering a function's properties is catalog-only", /*own=*/false);
      if (in.body.contains("volatility")) {
        plan.warnings.push_back(
            "changing " + signature + "'s volatility changes how the PLANNER may "
            "use it -- an IMMUTABLE function can be folded into an index "
            "expression and cached, a VOLATILE one cannot. Declaring a function "
            "more immutable than it is produces wrong answers from indexes "
            "built over it, and nothing will report that.");
      }
      return;
    }

    case IntentKind::kAlterView: {
      const auto& t = obs.table(qualified_obj);
      if (!t.value("exists", false)) {
        refuse(qualified_obj + " does not exist", qualified_obj + " does not exist");
        return;
      }
      const bool matview = t.value("kind", "") == "materialized_view";
      const std::string what = matview ? "MATERIALIZED VIEW " : "VIEW ";
      std::vector<std::string> sql;
      if (in.body.contains("to")) {
        sql.push_back("ALTER " + what + qualified_obj + " RENAME TO " +
                      detail::quote_identifier(in.body.value("to", "")) + ";");
      }
      if (in.body.contains("owner")) {
        sql.push_back("ALTER " + what + qualified_obj + " OWNER TO " +
                      detail::quote_identifier(in.body.value("owner", "")) + ";");
      }
      if (in.body.contains("options")) {
        std::vector<std::string> opts;
        for (const auto& o : in.body["options"]) opts.push_back(o.get<std::string>());
        sql.push_back("ALTER " + what + qualified_obj + " SET (" +
                      detail::join(opts, ", ") + ");");
      }
      emit(TxnClass::kRequired, std::move(sql),
           "AccessExclusiveLock on " + qualified_obj,
           "catalog-only; the view's definition is untouched", /*own=*/false);
      return;
    }

    case IntentKind::kAlterPolicy: {
      const auto& t = obs.table(qualified_tbl);
      const json policies = t.value("policies", json::object());
      if (!policies.contains(name)) {
        refuse("no policy named " + name + " on " + qualified_tbl,
               "no policy named " + name + " on " + qualified_tbl +
                   ". create_policy is the intent for a new one.");
        return;
      }
      std::string sql = "ALTER POLICY " + detail::quote_identifier(name) +
                        " ON " + sql_rel_tbl;
      if (in.body.contains("roles")) {
        std::vector<std::string> roles;
        for (const auto& r : in.body["roles"]) {
          roles.push_back(detail::quote_identifier(r.get<std::string>()));
        }
        sql += " TO " + detail::join(roles, ", ");
      }
      if (in.body.contains("using")) sql += " USING (" + in.body.value("using", "") + ")";
      if (in.body.contains("check")) {
        sql += " WITH CHECK (" + in.body.value("check", "") + ")";
      }
      emit(TxnClass::kRequired, {sql + ";"},
           "AccessExclusiveLock on " + qualified_tbl +
               " -- measured, the same lock CREATE POLICY takes",
           "changing a policy in place keeps its name and its place in the "
           "permissive/restrictive set, which dropping and recreating would not",
           /*own=*/false);
      plan.warnings.push_back(
          "this changes what rows the application sees the moment it commits, "
          "for sessions already connected. And you will probably not see it: an "
          "owner bypasses row-level security unless FORCE is set, and a "
          "superuser bypasses it regardless -- check the result as the "
          "application role, with SET ROLE.");
      return;
    }

    case IntentKind::kSetComment: {
      const auto ot = in.body.value("object_type", "");
      std::string target = schema.empty() ? detail::quote_identifier(name)
                                          : schema + "." + name;
      std::string stmt;
      if (ot == "COLUMN") {
        stmt = "COMMENT ON COLUMN " + sql_rel_tbl + "." +
               detail::quote_identifier(name) + " IS ";
      } else if (ot == "TRIGGER" || ot == "POLICY" || ot == "CONSTRAINT" ||
                 ot == "RULE") {
        stmt = "COMMENT ON " + ot + " " + detail::quote_identifier(name) +
               " ON " + sql_rel_tbl + " IS ";
      } else if (ot == "SCHEMA" || ot == "EXTENSION" || ot == "PUBLICATION" ||
                 ot == "SUBSCRIPTION") {
        stmt = "COMMENT ON " + ot + " " + detail::quote_identifier(name) + " IS ";
      } else {
        stmt = "COMMENT ON " + ot + " " + target + " IS ";
      }
      // The lock, measured per shape on 18.6. This said "AccessShareLock -- a
      // comment blocks nothing", which was never measured and is not what
      // PostgreSQL takes: a comment on a relation takes ShareUpdateExclusiveLock
      // on it, which reads and writes pass but VACUUM, ANALYZE, CREATE INDEX
      // CONCURRENTLY and other DDL on that relation wait for.
      std::string lock;
      if (ot == "TABLE" || ot == "COLUMN" || ot == "VIEW" ||
          ot == "MATERIALIZED VIEW" || ot == "INDEX" || ot == "SEQUENCE") {
        lock = "ShareUpdateExclusiveLock on the relation -- reads and writes "
               "continue; VACUUM, ANALYZE and other DDL on it wait";
      } else if (ot == "TRIGGER" || ot == "POLICY" || ot == "CONSTRAINT" ||
                 ot == "RULE") {
        lock = "AccessShareLock on " + qualified_tbl +
               ", and ShareUpdateExclusiveLock on the " + ot +
               " itself -- nothing that touches rows waits";
      } else {
        lock = "ShareUpdateExclusiveLock on the " + ot +
               " itself -- no table is locked";
      }
      emit(TxnClass::kRequired,
           {stmt + detail::quote_literal(in.body.value("comment", "")) + ";"},
           lock,
           "documentation is a change to schema state like any other, and this "
           "is the intent that changes one without recreating the object",
           /*own=*/false);
      return;
    }

    case IntentKind::kSetOwner: {
      const auto ot = in.body.value("object_type", "");
      const std::string target = schema.empty() ? detail::quote_identifier(name)
                                                : schema + "." + name;
      emit(TxnClass::kRequired,
           {"ALTER " + ot + " " + target + " OWNER TO " +
            detail::quote_identifier(in.body.value("owner", "")) + ";"},
           "AccessExclusiveLock on " + target,
           "catalog-only", /*own=*/false);
      plan.warnings.push_back(
          "changing the owner of " + target +
          " changes who bypasses row-level security on it, who its SECURITY "
          "DEFINER functions run as, and which role future grants are recorded "
          "as coming from. It is a privilege change, not bookkeeping.");
      return;
    }

    default: break;
  }
}

// --- schemas, extensions, types, functions, triggers, sequences ------------
//
// The object kinds that had no intent at all, so a repository could not
// describe a database from nothing. Each carries the same safeguards as the
// rest of the tool rather than being a thin wrapper (spike S18, 18.6):
//
//   * every drop refuses when something depends on the object, naming the
//     dependant that PostgreSQL would have named, and never emits CASCADE;
//   * ALTER TYPE ... ADD VALUE is IRREVERSIBLE -- "dropping an enum value is
//     not implemented" -- and the new label cannot be USED until the adding
//     transaction commits ("unsafe use of new value"), so the step forces a
//     boundary;
//   * CREATE OR REPLACE FUNCTION keeps the comment, grants, owner AND THE OID,
//     so dependants survive -- but it cannot change the return type, and the
//     drop-and-recreate that can loses all four;
//   * CREATE TRIGGER takes ShareRowExclusiveLock: it blocks writes, not reads.
namespace detail {

// "public.f(integer, text)" from the structured arguments. A function's
// identity is its argument types, so this is what DROP and REPLACE both need.
inline std::string function_signature(const Intent& in) {
  std::vector<std::string> types;
  for (const auto& a : in.body.value("arguments", json::array())) {
    types.push_back(a.value("type", ""));
  }
  // The argument TYPES stay as written -- they are type names, not identifiers,
  // and may legitimately be "timestamp with time zone" or "int[]". The schema
  // and routine name are identifiers and are quoted.
  return quote_identifier(in.body.value("schema", "")) + "." +
         quote_identifier(in.body.value("name", "")) + "(" +
         join(types, ", ") + ")";
}

}  // namespace detail

inline void plan_object(const Intent& in, const Observations& obs, Plan& plan,
                        std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};
  step.txn_class = TxnClass::kRequired;

  const auto schema = in.body.value("schema", "");
  const auto name = in.body.value("name", "");
  const auto qualified = schema + "." + name;
  const auto sql_rel = detail::quote_qualified(qualified);

  // Every drop in this family shares one refusal, because PostgreSQL shares one
  // behaviour: it names the dependants and stops. Doing the same beforehand
  // turns a failed migration into a plan that was never started.
  auto refuse_if_depended_on = [&](const json& o, const std::string& what) {
    const auto deps = o.value("depended_on_by", json::array());
    if (deps.empty()) return false;
    std::vector<std::string> names;
    for (const auto& d : deps) names.push_back(d.get<std::string>());
    step.action = Action::kConflict;
    step.why = what + " is depended on by " + std::to_string(names.size()) +
               " object(s)";
    plan.conflicts.push_back(
        "cannot drop " + what + ": " + detail::join(names, ", ") +
        " depend" + (names.size() == 1 ? "s" : "") +
        " on it. PostgreSQL would refuse this and suggest CASCADE; pg_laswell "
        "will not emit CASCADE, because it drops objects the spec never named. "
        "Remove them in earlier intents.");
    return true;
  };

  switch (in.kind) {
    case IntentKind::kCreateSchema: {
      const auto& o = obs.object("schema:" + schema);
      if (o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "schema " + schema + " already exists";
        return;
      }
      step.sql.push_back("CREATE SCHEMA " + detail::quote_identifier(schema) + ";");
      if (in.body.contains("owner")) {
        step.sql.push_back("ALTER SCHEMA " + detail::quote_identifier(schema) +
                           " OWNER TO " +
                           detail::quote_identifier(in.body.value("owner", "")) + ";");
      }
      step.sql.push_back("COMMENT ON SCHEMA " + detail::quote_identifier(schema) +
                         " IS " + detail::quote_literal(in.body.value("comment", "")) + ";");
      step.lock = "no lock on any existing object";
      step.why = "creating a schema locks nothing and is instant";
      return;
    }

    case IntentKind::kDropSchema: {
      const auto& o = obs.object("schema:" + schema);
      if (!o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "schema " + schema + " does not exist";
        return;
      }
      const auto contains = o.value("contains", json::array());
      if (!contains.empty()) {
        std::vector<std::string> names;
        for (const auto& c : contains) names.push_back(c.get<std::string>());
        step.action = Action::kConflict;
        step.why = "schema " + schema + " is not empty";
        plan.conflicts.push_back(
            "cannot drop schema " + schema + ": it still contains " +
            std::to_string(names.size()) + " object(s) -- " +
            detail::join(names, ", ") +
            ". Dropping a schema with CASCADE is the widest blast radius in "
            "this tool and pg_laswell will not do it; drop what is inside in "
            "earlier intents, where each one is named and reviewed.");
        return;
      }
      step.sql.push_back("DROP SCHEMA " + detail::quote_identifier(schema) + ";");
      step.lock = "AccessExclusiveLock on the schema";
      step.why = "the schema is empty, so this removes only the schema itself";
      return;
    }

    case IntentKind::kCreateExtension: {
      const auto ext = in.body.value("name", "");
      const auto& o = obs.object("extension:" + ext);
      if (o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "extension " + ext + " is already installed" +
                   (o.value("version", json()).is_string()
                        ? " at version " + o.value("version", "")
                        : "");
        return;
      }
      // Refuse a name the server cannot satisfy, rather than emitting a
      // statement that fails: the packages an extension needs are installed by
      // an administrator on the host, not by a migration.
      if (o.contains("available") && !o.value("available", true)) {
        step.action = Action::kConflict;
        step.why = ext + " is not available on this server";
        plan.conflicts.push_back(
            "extension \"" + ext + "\" is not in pg_available_extensions on "
            "this server, so CREATE EXTENSION would fail. Its files are "
            "installed on the host by a package, not by a migration -- this is "
            "an infrastructure prerequisite, not something the spec can fix.");
        detail::require_out_of_band(
            plan, "package", ext, "the database host",
            "the extension's files must be installed by a package -- typically "
            "postgresql-<version>-" + ext + " or a vendor build -- before any "
            "migration can create it",
            "SELECT 1 FROM pg_available_extensions WHERE name = " +
                detail::quote_literal(ext),
            /*blocking=*/true);
        return;
      }
      std::string sql = "CREATE EXTENSION " + detail::quote_identifier(ext);
      if (in.body.contains("schema")) {
        sql += " SCHEMA " + detail::quote_identifier(in.body.value("schema", ""));
      }
      if (in.body.contains("version")) {
        sql += " VERSION " + detail::quote_literal(in.body.value("version", ""));
      }
      step.sql.push_back(sql + ";");
      step.lock = "no lock on any existing object, but see the warning";
      step.why = "installing an extension creates every object it defines, in "
                 "one transaction";
      if (!in.body.contains("schema")) {
        plan.warnings.push_back(
            "create_extension for \"" + ext +
            "\" does not name a schema, so its objects land wherever "
            "search_path points when this runs -- measured, that is public by "
            "default. Where an extension lives affects every later query's "
            "search_path and every dump and restore, and moving it afterwards "
            "is far harder than choosing now. Name the schema.");
      }
      if (o.value("default_version", json()).is_string()) {
        plan.warnings.push_back(
            "this server would install \"" + ext + "\" at version " +
            o.value("default_version", "") +
            (in.body.contains("version") ? ", and the spec asks for " +
                                               in.body.value("version", "")
                                         : ", and the spec does not pin one") +
            ". An unpinned version means two databases can end up with "
            "different behaviour from the same repository.");
      }
      return;
    }

    case IntentKind::kDropExtension: {
      const auto ext = in.body.value("name", "");
      const auto& o = obs.object("extension:" + ext);
      if (!o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "extension " + ext + " is not installed";
        return;
      }
      if (refuse_if_depended_on(o, "extension " + ext)) return;
      step.sql.push_back("DROP EXTENSION " + detail::quote_identifier(ext) + ";");
      step.lock = "AccessExclusiveLock on every object the extension owns";
      step.why = "nothing outside the extension depends on it";
      plan.warnings.push_back(
          "dropping extension \"" + ext +
          "\" removes every function, type, operator and index method it "
          "defines. Any index using an operator class from it goes too, and "
          "queries written against it stop parsing.");
      return;
    }

    case IntentKind::kCreateType: {
      const auto& o = obs.object("type:" + qualified);
      const auto tk = in.body.value("type_kind", "");
      if (o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "type " + qualified + " already exists as a " +
                   o.value("type_kind", std::string("type"));
        if (o.value("type_kind", "") != tk) {
          step.action = Action::kConflict;
          plan.conflicts.push_back(
              "type " + qualified + " exists as a " + o.value("type_kind", "") +
              ", and the spec declares a " + tk + ". Those are different types "
              "with one name; drop the existing one in an earlier intent if it "
              "is really meant to be replaced.");
        }
        return;
      }
      if (tk == "enum") {
        std::vector<std::string> labels;
        for (const auto& l : in.body["labels"]) {
          labels.push_back(detail::quote_literal(l.get<std::string>()));
        }
        step.sql.push_back("CREATE TYPE " + sql_rel + " AS ENUM (" +
                           detail::join(labels, ", ") + ");");
        plan.warnings.push_back(
            "an enum's labels can be ADDED later but never removed -- measured: "
            "\"dropping an enum value is not implemented\". Every label in " +
            qualified + " is permanent for the life of the type, so a "
            "misspelling is repaired only by recreating the type and every "
            "column that uses it. A CHECK constraint over text is the "
            "reversible alternative.");
      } else if (tk == "domain") {
        std::string sql = "CREATE DOMAIN " + sql_rel + " AS " +
                          in.body.value("base", "");
        if (in.body.value("not_null", false)) sql += " NOT NULL";
        if (in.body.contains("check")) {
          sql += " CHECK (" + in.body.value("check", "") + ")";
        }
        step.sql.push_back(sql + ";");
      } else {
        std::vector<std::string> attrs;
        for (const auto& a : in.body["attributes"]) {
          attrs.push_back(detail::quote_identifier(a.value("name", "")) + " " +
                          a.value("type", ""));
        }
        step.sql.push_back("CREATE TYPE " + sql_rel + " AS (" +
                           detail::join(attrs, ", ") + ");");
      }
      step.sql.push_back("COMMENT ON " +
                         std::string(tk == "domain" ? "DOMAIN " : "TYPE ") +
                         sql_rel + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
      step.lock = "no lock on any existing object";
      step.why = "creating a type locks nothing";
      return;
    }

    case IntentKind::kDropType: {
      const auto& o = obs.object("type:" + qualified);
      if (!o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "type " + qualified + " does not exist";
        return;
      }
      if (refuse_if_depended_on(o, "type " + qualified)) return;
      step.sql.push_back("DROP TYPE " + sql_rel + ";");
      step.lock = "AccessExclusiveLock on the type";
      step.why = "nothing uses " + qualified;
      return;
    }

    case IntentKind::kAddEnumValue: {
      const auto& o = obs.object("type:" + qualified);
      const auto value = in.body.value("value", "");
      if (!o.value("exists", false)) {
        step.action = Action::kConflict;
        step.why = "type " + qualified + " does not exist";
        plan.conflicts.push_back(step.why);
        return;
      }
      for (const auto& l : o.value("enum_labels", json::array())) {
        if (l.get<std::string>() == value) {
          step.action = Action::kSatisfied;
          step.why = qualified + " already has the label " + value;
          return;
        }
      }
      std::string sql = "ALTER TYPE " + sql_rel + " ADD VALUE " +
                        detail::quote_literal(value);
      if (in.body.contains("before")) {
        sql += " BEFORE " + detail::quote_literal(in.body.value("before", ""));
      } else if (in.body.contains("after")) {
        sql += " AFTER " + detail::quote_literal(in.body.value("after", ""));
      }
      step.sql.push_back(sql + ";");
      // Measured: the new label cannot be USED until this transaction commits
      // -- "unsafe use of new value". Forcing the boundary here is what stops a
      // later intent in the same group from failing on it.
      step.own_transaction = true;
      step.lock = "no table lock; the type's row is updated";
      step.why =
          "added in its own transaction because PostgreSQL refuses to USE a new "
          "enum label until the transaction that added it has committed "
          "(\"unsafe use of new value\") -- so anything backfilling with " +
          value + " must come after this commits, which this boundary "
          "guarantees";
      plan.warnings.push_back(
          "adding \"" + value + "\" to " + qualified +
          " is IRREVERSIBLE: PostgreSQL has no way to remove an enum label "
          "(\"dropping an enum value is not implemented\"). There is no revert "
          "for this step, in this tool or by hand, short of recreating the type "
          "and every column that uses it.");
      return;
    }

    case IntentKind::kCreateFunction: {
      const auto signature = detail::function_signature(in);
      const auto& o = obs.object("function:" + qualified);
      std::vector<std::string> args;
      for (const auto& a : in.body.value("arguments", json::array())) {
        args.push_back((a.contains("name")
                            ? detail::quote_identifier(a.value("name", "")) + " "
                            : "") + a.value("type", ""));
      }
      const auto returns = in.body.value("returns", "");
      const bool exists = o.value("exists", false);
      // CREATE OR REPLACE keeps the comment, grants, owner AND the OID, so
      // dependent views survive -- measured. It cannot change the return type,
      // which is the one case that forces the destructive path.
      const bool return_changes =
          exists && o.value("returns", "") != returns;
      if (return_changes) {
        step.action = Action::kConflict;
        step.why = signature + " changes its return type from " +
                   o.value("returns", "") + " to " + returns;
        plan.conflicts.push_back(
            "cannot replace " + signature + ": its return type would change "
            "from " + o.value("returns", "") + " to " + returns +
            ", and PostgreSQL refuses that (\"cannot change return type of "
            "existing function\"). The only way through is DROP then CREATE, "
            "which loses the function's comment, its grants and its owner, and "
            "breaks every view that depends on it -- so it belongs in explicit "
            "drop_function and create_function intents, not hidden inside a "
            "replace.");
        return;
      }
      const auto routine = in.body.value("routine_kind", "FUNCTION");
      std::string sql = "CREATE OR REPLACE " + routine + " " + sql_rel + "(" +
                        detail::join(args, ", ") +
                        (routine == "PROCEDURE" ? ")" : ")\n  RETURNS " + returns) +
                        "\n  LANGUAGE " + in.body.value("language", "");
      if (in.body.contains("volatility")) sql += "\n  " + in.body.value("volatility", "");
      if (in.body.value("strict", false)) sql += "\n  STRICT";
      if (in.body.value("security_definer", false)) sql += "\n  SECURITY DEFINER";
      sql += "\nAS $laswell$" + in.body.value("body", "") + "$laswell$;";
      step.sql.push_back(sql);
      step.sql.push_back("COMMENT ON " + routine + " " + signature + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
      step.lock = "no lock on any table";
      step.why = exists
          ? "CREATE OR REPLACE keeps the comment, grants, owner and the "
            "function's OID, so every dependent view survives -- measured; a "
            "drop and recreate would lose all four"
          : "creating a function locks nothing";
      if (in.body.value("security_definer", false)) {
        plan.warnings.push_back(
            signature + " is SECURITY DEFINER: it runs with the OWNER's "
            "privileges, not the caller's, so it bypasses whatever the caller "
            "is otherwise denied -- including row-level security. Set an "
            "explicit search_path inside the body, or a caller can change what "
            "the function resolves.");
      }
      return;
    }

    case IntentKind::kDropFunction: {
      const auto signature = detail::function_signature(in);
      const auto& o = obs.object("function:" + qualified);
      if (!o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "no function " + signature;
        return;
      }
      if (refuse_if_depended_on(o, "function " + signature)) return;
      step.sql.push_back("DROP " + in.body.value("routine_kind", "FUNCTION") +
                         " " + signature + ";");
      step.lock = "AccessExclusiveLock on the function";
      step.why = "nothing depends on " + signature;
      return;
    }

    case IntentKind::kCreateSequence: {
      const auto& o = obs.object("sequence:" + qualified);
      if (o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "sequence " + qualified + " already exists";
        return;
      }
      std::string sql = "CREATE SEQUENCE " + sql_rel;
      if (in.body.contains("increment")) {
        sql += " INCREMENT BY " + std::to_string(in.body.value("increment", 1));
      }
      if (in.body.contains("start")) {
        sql += " START WITH " + std::to_string(in.body.value("start", 1));
      }
      if (in.body.contains("owned_by")) {
        sql += " OWNED BY " + in.body.value("owned_by", "");
      }
      step.sql.push_back(sql + ";");
      step.sql.push_back("COMMENT ON SEQUENCE " + sql_rel + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
      step.lock = "no lock on any existing object";
      step.why = "creating a sequence locks nothing";
      if (!in.body.contains("owned_by")) {
        plan.warnings.push_back(
            "sequence " + qualified +
            " is not OWNED BY a column, so it survives every table that uses "
            "it and is not dropped with them. That is occasionally what is "
            "wanted and usually an oversight.");
      }
      return;
    }

    case IntentKind::kDropSequence: {
      const auto& o = obs.object("sequence:" + qualified);
      if (!o.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = "sequence " + qualified + " does not exist";
        return;
      }
      if (refuse_if_depended_on(o, "sequence " + qualified)) return;
      step.sql.push_back("DROP SEQUENCE " + sql_rel + ";");
      step.lock = "AccessExclusiveLock on the sequence";
      step.why = "nothing depends on " + qualified;
      return;
    }

    case IntentKind::kDropView: {
      const auto& t = obs.table(qualified);
      if (!t.value("exists", false)) {
        step.action = Action::kSatisfied;
        step.why = qualified + " does not exist";
        return;
      }
      const auto kind = t.value("kind", "");
      if (kind != "view" && kind != "materialized_view") {
        step.action = Action::kConflict;
        step.why = qualified + " is a " + kind + ", not a view";
        plan.conflicts.push_back(
            qualified + " is a " + kind +
            ". drop_view will not drop a table; drop_table is the intent that "
            "says so out loud, and warns about the data.");
        return;
      }
      const json dependent = t.value("dependent_views", json::object());
      if (!dependent.empty()) {
        std::vector<std::string> names;
        for (const auto& [n, v] : dependent.items()) { (void)v; names.push_back(n); }
        step.action = Action::kConflict;
        step.why = qualified + " has views stacked on it";
        plan.conflicts.push_back(
            "cannot drop " + qualified + ": " + detail::join(names, ", ") +
            " read it. Drop them first, in earlier intents. CASCADE would take "
            "the whole stack, which is measured to leave zero views standing.");
        return;
      }
      step.sql.push_back(std::string("DROP ") +
                         (kind == "materialized_view" ? "MATERIALIZED VIEW "
                                                      : "VIEW ") +
                         sql_rel + ";");
      step.lock = "AccessExclusiveLock on " + qualified;
      step.why = "nothing reads " + qualified;
      if (kind == "materialized_view") {
        plan.warnings.push_back(
            qualified +
            " is a materialized view, so this discards its stored data as well "
            "as its definition. Recreating it re-runs the query in full.");
      }
      return;
    }

    default: break;
  }
}

// --- row security, policies, triggers, grants ------------------------------
//
// These emit one statement each, and they belong here by the second test: every
// one is a change to schema state, applied once. They are also the changes
// whose EFFECT is least visible from the session that makes them, which is
// where the planning value is.
//
// Locks, measured on 18.6:
//   ALTER TABLE ... DISABLE TRIGGER   ShareRowExclusiveLock  (blocks writes,
//                                                             not reads)
//   ENABLE ROW LEVEL SECURITY         AccessExclusiveLock
//   CREATE POLICY                     AccessExclusiveLock
//   GRANT                             AccessShareLock        (cheap)
inline void plan_security(const Intent& in, const Observations& obs, Plan& plan,
                          std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  // A grant or revoke may name something that is not a relation at all, so the
  // table guard applies to the kinds that really are table-scoped.
  const bool table_scoped =
      in.kind != IntentKind::kGrant && in.kind != IntentKind::kRevoke;
  if (table_scoped && !t.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = qualified + " does not exist";
    plan.conflicts.push_back(step.why);
    return;
  }
  step.txn_class = TxnClass::kRequired;

  switch (in.kind) {
    case IntentKind::kSetRowSecurity: {
      const bool want = in.body.value("enabled", false);
      const bool force = in.body.value("force", false);
      const json rls = t.value("row_security", json::object());
      if (rls.value("enabled", false) == want &&
          rls.value("forced", false) == force) {
        step.action = Action::kSatisfied;
        step.why = "row security on " + qualified + " is already " +
                   (want ? "enabled" : "disabled") +
                   (force ? " and forced" : "");
        return;
      }
      step.sql.push_back("ALTER TABLE " + sql_rel +
                         (want ? " ENABLE" : " DISABLE") +
                         " ROW LEVEL SECURITY;");
      if (want) {
        step.sql.push_back("ALTER TABLE " + sql_rel +
                           (force ? " FORCE" : " NO FORCE") +
                           " ROW LEVEL SECURITY;");
      }
      step.lock = "AccessExclusiveLock on " + qualified;
      step.why = std::string(want ? "enabling" : "disabling") +
                 " row-level security is a catalog change, and its effect is "
                 "immediate for every session already connected";

      // The measured trap, and the reason this kind is worth having. Enabling
      // RLS with no policy is not a no-op: it is a default deny.
      if (want) {
        const json policies = t.value("policies", json::object());
        if (policies.empty()) {
          plan.warnings.push_back(
              "enabling row-level security on " + qualified +
              " with NO POLICY hides every row from every non-owner. Measured "
              "on 18.6: an application role reading the table went from 1000 "
              "rows to 0, with no error -- the query succeeds and returns "
              "nothing. Create the policies in EARLIER intents than this one.");
        }
        plan.warnings.push_back(
            "you will probably not be able to see this working. Measured: a "
            "table's OWNER bypasses row-level security unless FORCE is also "
            "set" + std::string(force ? " (this plan sets it)" : "") +
            ", and a SUPERUSER bypasses it whatever either flag says. "
            "Verifying an RLS change from a superuser session shows no change "
            "at all, however wrong the policy is. Check it as the application "
            "role, with SET ROLE.");
      }
      step.detail["enabled"] = want;
      step.detail["forced"] = force;
      return;
    }

    case IntentKind::kCreatePolicy: {
      const auto name = in.body.value("name", "");
      const json policies = t.value("policies", json::object());
      if (policies.contains(name)) {
        step.action = Action::kSatisfied;
        step.why = "policy " + name + " already exists on " + qualified;
        return;
      }
      std::string sql = "CREATE POLICY " + detail::quote_identifier(name) +
                        " ON " + sql_rel;
      if (in.body.contains("command")) sql += " FOR " + in.body.value("command", "");
      if (in.body.contains("roles")) {
        std::vector<std::string> roles;
        for (const auto& r : in.body["roles"]) {
          roles.push_back(detail::quote_identifier(r.get<std::string>()));
        }
        sql += " TO " + detail::join(roles, ", ");
      }
      if (in.body.contains("using")) sql += " USING (" + in.body.value("using", "") + ")";
      if (in.body.contains("check")) {
        sql += " WITH CHECK (" + in.body.value("check", "") + ")";
      }
      step.sql.push_back(sql + ";");
      step.lock = "AccessExclusiveLock on " + qualified;
      step.why = "adding a policy is a catalog change, and it takes effect for "
                 "sessions already connected";
      step.detail["policy"] = name;
      if (!t.value("row_security", json::object()).value("enabled", false)) {
        plan.warnings.push_back(
            "policy \"" + name + "\" is being created on " + qualified +
            ", which does not have row-level security ENABLED. The policy is "
            "stored and does nothing at all until it is. That is the safe "
            "order to write it in -- policies first, then set_row_security -- "
            "but only if the enabling intent actually follows.");
      }
      if (!in.body.contains("check") && in.body.contains("command") &&
          in.body.value("command", "") != "SELECT") {
        plan.warnings.push_back(
            "policy \"" + name + "\" has USING but no WITH CHECK. USING filters "
            "the rows a statement may SEE; WITH CHECK constrains the rows it "
            "may WRITE. With only USING, a role can insert or update a row "
            "into a state its own policy would not have let it read back.");
      }
      return;
    }

    case IntentKind::kDropPolicy: {
      const auto name = in.body.value("name", "");
      const json policies = t.value("policies", json::object());
      if (!policies.contains(name)) {
        step.action = Action::kSatisfied;
        step.why = "no policy named " + name + " on " + qualified;
        return;
      }
      step.sql.push_back("DROP POLICY " + detail::quote_identifier(name) +
                         " ON " + sql_rel + ";");
      step.lock = "AccessExclusiveLock on " + qualified;
      step.why = "dropping a policy is a catalog change";
      step.detail["policy"] = name;
      if (policies.size() == 1 &&
          t.value("row_security", json::object()).value("enabled", false)) {
        plan.warnings.push_back(
            "\"" + name + "\" is the LAST policy on " + qualified +
            " and row-level security stays enabled, so afterwards every "
            "non-owner sees zero rows -- silently, with no error. If the "
            "intention is to stop filtering, disable row security in the same "
            "migration.");
      }
      return;
    }

    case IntentKind::kSetTriggerState: {
      const auto name = in.body.value("trigger", "");
      const bool want = in.body.value("enabled", false);
      const json triggers = t.value("triggers", json::object());
      if (!triggers.contains(name)) {
        step.action = Action::kConflict;
        step.why = "no trigger named " + name + " on " + qualified;
        plan.conflicts.push_back(step.why);
        return;
      }
      if (triggers[name].value("enabled", true) == want) {
        step.action = Action::kSatisfied;
        step.why = "trigger " + name + " is already " +
                   (want ? "enabled" : "disabled");
        return;
      }
      step.sql.push_back("ALTER TABLE " + sql_rel +
                         (want ? " ENABLE TRIGGER " : " DISABLE TRIGGER ") +
                         detail::quote_identifier(name) + ";");
      step.lock = "ShareRowExclusiveLock on " + qualified +
                  " -- blocks writes, not reads";
      step.why =
          "measured on 18.6: this takes ShareRowExclusiveLock rather than the "
          "AccessExclusiveLock most ALTER TABLE forms need, so readers are "
          "unaffected";
      step.detail["trigger"] = name;
      if (!want) {
        plan.warnings.push_back(
            "while trigger \"" + name + "\" is disabled, whatever it maintains "
            "stops being maintained -- an audit row not written, a denormalised "
            "column not updated, a total not adjusted. Nothing records the gap, "
            "and re-enabling does not backfill it. If rows change in between, "
            "they will need repairing explicitly.");
      }
      return;
    }

    case IntentKind::kCreateTrigger: {
      const auto name = in.body.value("name", "");
      const json triggers = t.value("triggers", json::object());
      if (triggers.contains(name)) {
        step.action = Action::kSatisfied;
        step.why = "trigger " + name + " already exists on " + qualified;
        return;
      }
      std::vector<std::string> events;
      for (const auto& e : in.body.value("events", json::array())) {
        events.push_back(e.get<std::string>());
      }
      std::string sql = "CREATE TRIGGER " + detail::quote_identifier(name) +
                        " " + in.body.value("timing", "") + " " +
                        detail::join(events, " OR ") + " ON " + sql_rel +
                        " FOR EACH " + in.body.value("for_each", "ROW");
      if (in.body.contains("when")) sql += " WHEN (" + in.body.value("when", "") + ")";
      sql += " EXECUTE FUNCTION " + in.body.value("function", "") + ";";
      step.sql.push_back(sql);
      // Measured: not AccessExclusiveLock. Readers are unaffected.
      step.lock = "ShareRowExclusiveLock on " + qualified +
                  " -- blocks writes, not reads";
      step.why =
          "creating a trigger takes ShareRowExclusiveLock rather than the "
          "AccessExclusiveLock most ALTER TABLE forms need, so reads continue "
          "throughout";
      step.detail["trigger"] = name;
      plan.warnings.push_back(
          "trigger \"" + name + "\" starts firing at commit, for every row "
          "changed from then on -- and for none of the rows already there. If "
          "it maintains something derived, the existing rows need a backfill "
          "intent to match.");
      return;
    }

    case IntentKind::kDropTrigger: {
      const auto name = in.body.value("name", "");
      const json triggers = t.value("triggers", json::object());
      if (!triggers.contains(name)) {
        step.action = Action::kSatisfied;
        step.why = "no trigger named " + name + " on " + qualified;
        return;
      }
      step.sql.push_back("DROP TRIGGER " + detail::quote_identifier(name) +
                         " ON " + sql_rel + ";");
      step.lock = "AccessExclusiveLock on " + qualified;
      step.why = "dropping a trigger is a catalog change";
      step.detail["trigger"] = name;
      plan.warnings.push_back(
          "whatever trigger \"" + name + "\" maintained stops being "
          "maintained at commit, permanently. Unlike disabling it, this cannot "
          "be undone by re-enabling: the definition is gone and must be "
          "recreated from the spec.");
      return;
    }

    default: break;  // grant / revoke below
  }

  // grant / revoke
  const bool granting = in.kind == IntentKind::kGrant;
  const auto object_type = in.body.value("object_type", "TABLE");
  std::vector<std::string> privs;
  for (const auto& pv : in.body.value("privileges", json::array())) {
    privs.push_back(pv.get<std::string>());
  }
  std::vector<std::string> roles;
  for (const auto& r : in.body.value(granting ? "to" : "from", json::array())) {
    const auto name = r.get<std::string>();
    roles.push_back(name == "PUBLIC" ? "PUBLIC" : detail::quote_identifier(name));
  }
  std::string cols;
  if (in.body.contains("columns")) {
    std::vector<std::string> cs;
    for (const auto& cn : in.body["columns"]) {
      cs.push_back(detail::quote_identifier(cn.get<std::string>()));
    }
    // The column list goes after the PRIVILEGE, not after the relation. The
    // other order is a syntax error -- found once already, by running it.
    cols = " (" + detail::join(cs, ", ") + ")";
  }
  // What the privileges are ON. A table grant names schema.table; every other
  // object type names itself, and ALL ... IN SCHEMA is a third shape again.
  std::string target;
  if (object_type == "TABLE") {
    target = in.body.value("all_in_schema", false)
                 ? "ALL TABLES IN SCHEMA " +
                       detail::quote_identifier(in.body.value("schema", ""))
                 : "TABLE " + detail::quote_qualified(qualified);
  } else if (object_type == "FUNCTION") {
    target = "FUNCTION " + detail::function_signature(in);
  } else if (object_type == "SCHEMA" || object_type == "DATABASE") {
    target = object_type + " " +
             detail::quote_identifier(in.body.value("name", ""));
  } else {
    target = object_type + " " + in.body.value("schema", "") + "." +
             in.body.value("name", "");
  }
  step.sql.push_back(std::string(granting ? "GRANT " : "REVOKE ") +
                     detail::join(privs, ", ") + cols +
                     " ON " + target + (granting ? " TO " : " FROM ") +
                     detail::join(roles, ", ") + ";");
  step.lock = "AccessShareLock on " + target +
              " -- measured; a privilege change does not block anything";
  if (in.body.value("all_in_schema", false)) {
    plan.warnings.push_back(
        "ALL TABLES IN SCHEMA applies to the tables that exist RIGHT NOW. A "
        "table created afterwards gets nothing, and the repository will not "
        "notice -- alter_default_privileges is what governs future objects, "
        "and this intent is not it.");
  }
  step.why = std::string(granting ? "granting" : "revoking") +
             " takes only AccessShareLock, so this is safe on a busy table at "
             "any size";
  step.detail["privileges"] = privs;
  if (!granting) {
    plan.warnings.push_back(
        "a revoke takes effect for sessions that are ALREADY CONNECTED, on "
        "their next statement. An application holding a pool of connections "
        "starts failing immediately, not at its next deploy.");
  }
}


// --- create_table / drop_table ---------------------------------------------
//
// These emit one statement whatever the database looks like, so the original
// rule -- a kind must make a real decision -- excluded them. That was the wrong
// instrument. The second test decides it: a migration is a change to schema
// state applied exactly once, and creating a table is the clearest example
// there is. A repository that cannot express the tables it depends on describes
// a database that does not exist.
namespace detail {
// Defined below with attach_partition, whose bound syntax this shares: the two
// kinds must not disagree about how a bound is written.
inline std::string bounds_as_for_values(const Intent& in);
}  // namespace detail

// create_table with partition_of: CREATE TABLE child PARTITION OF parent.
//
// Measured on 18.6, and the measurements are the plan:
//   - it takes AccessExclusiveLock on the PARENT (and on its DEFAULT
//     partition, if there is one): every read and write on the parent waits
//     until it commits -- a SELECT on the parent timed out behind it. ATTACH
//     PARTITION takes only ShareUpdateExclusiveLock on the parent, which is
//     the lighter route for a busy one.
//   - beside a DEFAULT partition it reads every row of the default to prove
//     none belongs to the new bound (47 ms for 1M rows), and a row that does
//     fails the statement: "updated partition constraint for default
//     partition would be violated by some row". The dry run executes it, so
//     that is found before anything commits.
//   - refused by PostgreSQL, and so here where the reading shows it first: a
//     parent that is not partitioned, a second DEFAULT. An overlapping bound
//     is refused too ("would overlap partition"), and is left to the dry run:
//     the bounds of existing partitions are not read.
//   - accepted: hash bounds, an UNLOGGED child of a logged parent, a child
//     that is itself partitioned, storage options.
inline void plan_create_partition(const Intent& in, const Observations& obs,
                                  Plan& plan, Step& step) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto parent = in.body.value("partition_of", "");
  const auto& t = obs.table(qualified);
  const auto& p = obs.table(parent);
  const auto refuse = [&](const std::string& why, const std::string& more) {
    step.action = Action::kConflict;
    step.why = why;
    plan.conflicts.push_back(why + (more.empty() ? "" : ". " + more));
  };

  if (t.value("exists", false)) {
    for (const auto& already : p.value("partitions", json::array())) {
      if (already.is_string() && already.get<std::string>() == qualified) {
        step.action = Action::kSatisfied;
        step.why = qualified + " is already a partition of " + parent;
        return;
      }
    }
    refuse(qualified + " exists and is not a partition of " + parent,
           "attach_partition adopts an existing table as a partition, and takes "
           "only ShareUpdateExclusiveLock on the parent to do it");
    return;
  }
  if (!p.value("exists", false)) {
    refuse(parent + " does not exist, so nothing can be a partition of it",
           "Create it with create_table and partition_by, in an earlier intent.");
    return;
  }
  if (p.value("kind", "") != "partitioned_table") {
    refuse(parent + " is a " + p.value("kind", std::string("relation")) +
               ", not a partitioned table",
           "PostgreSQL refuses it (\"is not partitioned\"). A table is "
           "partitioned when it is created, with partition_by.");
    return;
  }
  // The strategy is the first word of the key: RANGE, LIST or HASH. A parent
  // projected from an earlier intent carries its partition_by text instead.
  std::string key = p.value("partition_key", std::string());
  if (key.empty()) key = p.value("partition_by", std::string());
  std::string strategy = key.substr(0, key.find_first_of(" ("));
  for (auto& ch : strategy) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  const bool deflt = in.body.value("default", false);
  const char* bound = in.body.contains("modulus") ? "HASH"
                      : in.body.contains("values") ? "LIST"
                      : deflt ? "DEFAULT" : "RANGE";
  if (!strategy.empty()) {
    if (deflt && strategy == "HASH") {
      refuse(parent + " is hash partitioned, and a hash-partitioned table has "
                      "no DEFAULT partition",
             "Every value hashes to some remainder, so there is nothing for a "
             "default to hold. Create one partition per remainder.");
      return;
    }
    if (!deflt && strategy != bound) {
      refuse(parent + " is partitioned by " + strategy + ", and this bound is " + bound,
             std::string("Use ") +
                 (strategy == "RANGE" ? "\"from\" and \"to\""
                  : strategy == "LIST" ? "\"values\""
                                       : "\"modulus\" and \"remainder\"") +
                 " for a partition of " + parent + ".");
      return;
    }
  }
  const auto existing_default = p.value("default_partition", json(nullptr));
  if (deflt && existing_default.is_string()) {
    refuse(parent + " already has a DEFAULT partition, " +
               existing_default.get<std::string>(),
           "PostgreSQL refuses a second one (\"conflicts with existing default "
           "partition\").");
    return;
  }

  std::string sql = std::string("CREATE ") +
                    (in.body.value("unlogged", false) ? "UNLOGGED " : "") +
                    "TABLE " + sql_rel + " PARTITION OF " +
                    detail::quote_qualified(parent) + " " +
                    detail::bounds_as_for_values(in);
  if (in.body.contains("partition_by")) {
    sql += " PARTITION BY " + in.body.value("partition_by", "");
  }
  const json options = in.body.value("options", json::object());
  if (!options.empty()) sql += " WITH (" + storage_parameters(options) + ")";
  step.sql.push_back(sql + ";");
  step.sql.push_back("COMMENT ON TABLE " + sql_rel + " IS " +
                     detail::quote_literal(in.body.value("comment", "")) + ";");

  step.action = Action::kApply;
  step.txn_class = TxnClass::kRequired;
  step.detail["partition_of"] = parent;
  step.detail["bound"] = detail::bounds_as_for_values(in);
  std::string locked = parent;
  if (existing_default.is_string()) locked += " and " + existing_default.get<std::string>();
  step.lock = "AccessExclusiveLock on " + locked +
              " -- measured: reads and writes on the parent wait until this "
              "commits";
  step.why = qualified + " is created as a partition of " + parent +
             ", taking its columns from it rather than restating them";
  plan.warnings.push_back(
      "Creating a partition locks " + parent + " against every read and write "
      "until the step commits. It is brief -- the new table is empty -- but it "
      "queues behind any long transaction on " + parent + " (lock_timeout "
      "bounds that). On a busy parent the lighter route is create_table without "
      "partition_of, then attach_partition, which takes only "
      "ShareUpdateExclusiveLock on the parent.");
  if (existing_default.is_string()) {
    const auto rows = p.value("default_partition_rows", json(nullptr));
    step.detail["default_partition"] = existing_default;
    step.detail["default_partition_rows"] = rows;
    plan.warnings.push_back(
        "Beside the DEFAULT partition " + existing_default.get<std::string>() +
        (rows.is_number() ? " (" + std::to_string(rows.get<long long>()) +
                                " estimated rows)"
                          : std::string()) +
        ", every row of it is read under lock to prove none belongs to the new "
        "bound -- measured, 47 ms for 1M rows. One that does fails the step, "
        "in the job: the dry run does not read the default under that lock.");
    do_not_rehearse(step, detail::kHeavyNotRehearsed, /*leaves_gap=*/true);
  }
  if (in.body.value("unlogged", false)) {
    plan.warnings.push_back(
        qualified + " is UNLOGGED: it is not written to WAL, so it is not "
        "replicated to any standby and its rows do not survive a crash. That is "
        "a durability decision, not a performance setting.");
  }
}

inline void plan_create_table(const Intent& in, const Observations& obs,
                              Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);

  if (in.body.contains("partition_of")) {
    plan_create_partition(in, obs, plan, step);
    return;
  }

  if (t.value("exists", false)) {
    // Deliberately NOT compared column by column. A table that exists with a
    // different shape is a conflict the author has to look at, and quietly
    // reporting "satisfied" over a table that differs would be the worst
    // possible answer -- it is how a migration silently does nothing.
    step.action = Action::kSatisfied;
    step.why = qualified + " already exists";
    plan.warnings.push_back(
        qualified +
        " already exists, so create_table is reported satisfied WITHOUT "
        "comparing its columns to the spec. This kind proves absence, not "
        "shape: if the existing table might differ, check it, or express the "
        "difference as add_column and alter_column_type intents which do "
        "compare.");
    return;
  }

  std::vector<std::string> defs;
  std::vector<std::string> comments;
  for (const auto& col : in.body.value("columns", json::array())) {
    const auto name = col.value("name", "");
    std::string d = detail::quote_identifier(name) + " " + col.value("type", "");
    if (col.contains("default")) d += " DEFAULT " + col.value("default", "");
    if (!col.value("nullable", true)) d += " NOT NULL";
    defs.push_back(d);
    comments.push_back("COMMENT ON COLUMN " + sql_rel + "." +
                       detail::quote_identifier(name) + " IS " +
                       detail::quote_literal(col.value("comment", "")) + ";");
  }
  if (in.body.contains("primary_key")) {
    std::vector<std::string> pk;
    for (const auto& c : in.body["primary_key"]) {
      pk.push_back(detail::quote_identifier(c.get<std::string>()));
    }
    // Inline, and only here. On an EMPTY table there is no scan to avoid and
    // nothing to lock out, so the two-step add_primary_key recipe would be
    // machinery for nothing.
    if (in.body.value("without_overlaps", false)) {
      // The table is not there to ask, so only what the declared types make
      // certain is refused here; the rest is the server's to say, in the dry
      // run. Measured on 18.6: "column ... in WITHOUT OVERLAPS is not a range
      // or multirange type", and without btree_gist "data type bigint has no
      // default operator class for access method gist".
      std::map<std::string, std::string> declared;
      for (const auto& col : in.body.value("columns", json::array())) {
        declared[col.value("name", "")] = col.value("type", "");
      }
      const auto period = in.body["primary_key"].back().get<std::string>();
      std::string refusal;
      if (detail::known_scalar_type(declared[period])) {
        refusal = "without_overlaps makes the last column of the key, " + period +
                  ", the period, and it is declared " + declared[period] +
                  ". A period is one range or multirange column -- daterange, "
                  "tstzrange -- not a date or a pair of them.";
      } else if (!obs.object("extension:btree_gist").value("exists", false)) {
        for (std::size_t i = 0; i + 1 < in.body["primary_key"].size(); ++i) {
          const auto c = in.body["primary_key"][i].get<std::string>();
          if (!detail::known_scalar_type(declared[c])) continue;
          refusal = "a primary key with a period is a GiST index, and GiST has no "
                    "operator class for " + c + " (" + declared[c] + ") without the "
                    "extension btree_gist, which is not installed. Add a "
                    "create_extension intent for btree_gist before this one.";
          break;
        }
      }
      if (!refusal.empty()) {
        step.action = Action::kConflict;
        step.why = "the primary key of " + qualified + " cannot be built as declared";
        plan.conflicts.push_back("create_table " + qualified + ": " + refusal);
        return;
      }
      pk.back() += " WITHOUT OVERLAPS";
    }
    defs.push_back("PRIMARY KEY (" + detail::join(pk, ", ") + ")");
  }

  std::string sql = std::string("CREATE ") +
                    (in.body.value("unlogged", false) ? "UNLOGGED " : "") +
                    "TABLE " + sql_rel + " (\n  " + detail::join(defs, ",\n  ") +
                    "\n)";
  if (in.body.contains("partition_by")) {
    sql += " PARTITION BY " + in.body.value("partition_by", "");
  }
  // WITH comes after PARTITION BY in CREATE TABLE's grammar, which is the
  // reverse of how they read. Storage parameters at CREATE time rather than a
  // second set_table_options intent: a table's fillfactor is a property of the
  // table, and splitting it meant the spec that creates the table did not fully
  // describe it.
  const json options = in.body.value("options", json::object());
  if (!options.empty()) {
    sql += " WITH (" + storage_parameters(options) + ")";
  }
  step.sql.push_back(sql + ";");
  step.sql.push_back("COMMENT ON TABLE " + sql_rel + " IS " +
                     detail::quote_literal(in.body.value("comment", "")) + ";");
  for (auto& c : comments) step.sql.push_back(std::move(c));

  step.txn_class = TxnClass::kRequired;
  step.lock = "no lock on any existing object -- the table does not exist yet";
  step.why =
      "creating a table locks nothing and scans nothing, whatever else is "
      "happening; the risk of this intent is what it OMITS, not what it does";
  step.detail["columns"] = static_cast<int>(defs.size());
  if (in.body.value("unlogged", false)) {
    plan.warnings.push_back(
        qualified +
        " is UNLOGGED: it is not written to WAL, so it is not replicated to "
        "any standby and its contents do not survive a crash. That is a "
        "durability decision, not a performance setting.");
  }
}

inline void plan_drop_table(const Intent& in, const Observations& obs,
                            Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);

  if (!t.value("exists", false)) {
    step.action = Action::kSatisfied;
    step.why = qualified + " does not exist";
    return;
  }

  // Both kinds of dependant, because PostgreSQL refuses for either and the
  // catalog shows both beforehand (measured, S17).
  std::vector<std::string> blockers;
  const json blocking_views = t.value("dependent_views", json::object());
  for (const auto& [name, v] : blocking_views.items()) {
    (void)v;
    blockers.push_back("view " + name);
  }
  for (const auto& fk : t.value("referenced_by", json::array())) {
    blockers.push_back("foreign key " + fk.get<std::string>());
  }
  if (!blockers.empty()) {
    step.action = Action::kConflict;
    step.why = qualified + " has " + std::to_string(blockers.size()) +
               " dependant(s)";
    plan.conflicts.push_back(
        "cannot drop " + qualified + ": " + detail::join(blockers, ", ") +
        " depend on it. Remove them in earlier intents, where each removal is "
        "written down and reviewed. pg_laswell will not emit CASCADE, which "
        "would drop every one of those objects without the spec ever naming "
        "them.");
    return;
  }

  step.txn_class = TxnClass::kRequired;
  step.sql.push_back("DROP TABLE " + sql_rel + ";");
  step.lock = "AccessExclusiveLock on " + qualified;
  // Measured on 18.6: dropping a partition takes the same lock on its parent
  // and on the parent's DEFAULT partition, and dropping a table with a foreign
  // key takes it on the table the key references.
  if (t.value("is_partition", false)) {
    step.lock += ", on its parent table and on the parent's DEFAULT partition "
                 "if there is one -- every query against every partition waits";
  }
  {
    std::set<std::string> referenced;
    const json constraints = t.value("constraints", json::object());
    for (const auto& [cname, k] : constraints.items()) {
      (void)cname;
      const auto ref = k.value("references", json());
      if (ref.is_string() && ref.get<std::string>() != qualified) {
        referenced.insert(ref.get<std::string>());
      }
    }
    for (const auto& r : referenced) step.lock += ", and on " + r + " (a foreign key references it)";
  }
  step.why =
      "nothing depends on " + qualified +
      ", so the drop is a brief catalog change whatever the table's size";
  plan.warnings.push_back(
      "dropping " + qualified + " is irreversible. " +
      detail::human_bytes(detail::table_data(obs, qualified, in).bytes) +
      " and roughly " + std::to_string(detail::table_data(obs, qualified, in).rows) +
      " rows go at commit, and no revert recovers them. If the data may be "
      "wanted, copy it out in an earlier intent.");
}

// --- rename_table / rename_column / rename_constraint ----------------------
//
// Measured (spike S17, 18.6): a rename needs NONE of the S13 view machinery.
// Dependencies are held by OID, so the catalog repairs itself -- after
// renaming a column, the dependent view's definition became
// "SELECT id, value AS amount FROM t" on its own, views stacked on it stayed
// queryable, and the index, CHECK and foreign-key definitions all followed.
// The lock is AccessExclusiveLock on the table alone; no view is locked.
//
// What does NOT change is the part people expect to. The view keeps its own
// output column name, so after renaming amount to value the view still exposes
// a column called "amount". That is good for compatibility and it means the
// rename does not reach anything reading through a view -- half-done, from the
// application's point of view, and silently. Saying so is most of the value
// this intent kind adds.
inline void plan_rename(const Intent& in, const Observations& obs, Plan& plan,
                        std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto to = in.body.value("to", "");

  if (!t.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = qualified + " does not exist";
    plan.conflicts.push_back(step.why);
    return;
  }

  step.txn_class = TxnClass::kRequired;
  step.lock = "AccessExclusiveLock on " + qualified +
              " only -- dependent views are not locked and not rebuilt";
  step.detail["to"] = to;

  const json views = t.value("dependent_views", json::object());

  if (in.kind == IntentKind::kRenameTable) {
    if (in.table() == to) {
      step.action = Action::kSatisfied;
      step.why = qualified + " is already named " + to;
      return;
    }
    step.sql.push_back("ALTER TABLE " + sql_rel + " RENAME TO " +
                       detail::quote_identifier(to) + ";");
    step.why =
        "renaming a table is catalog-only, and every index, constraint and "
        "dependent view follows it by OID -- measured, not assumed";
    if (!views.empty()) {
      plan.warnings.push_back(
          std::to_string(views.size()) + " view(s) read " + qualified +
          " and will follow the rename automatically -- their stored "
          "definitions are rewritten to name " + to +
          ". Nothing in the database breaks. What breaks is anything holding "
          "the OLD name as text: application SQL, a search_path-dependent "
          "script, a dashboard query.");
    }
    return;
  }

  if (in.kind == IntentKind::kRenameColumn) {
    const auto column = in.body.value("column", "");
    const json columns = t.value("columns", json::object());
    if (columns.contains(to) && !columns.contains(column)) {
      step.action = Action::kSatisfied;
      step.why = qualified + "." + to + " already exists and " + column +
                 " does not, so the rename has been applied";
      return;
    }
    if (!columns.contains(column)) {
      step.action = Action::kConflict;
      step.why = qualified + "." + column + " does not exist";
      plan.conflicts.push_back(step.why);
      return;
    }
    if (columns.contains(to)) {
      step.action = Action::kConflict;
      step.why = qualified + "." + to + " already exists";
      plan.conflicts.push_back(
          "cannot rename " + qualified + "." + column + " to " + to +
          ": a column of that name is already there. Drop or rename it first, "
          "in an earlier intent.");
      return;
    }
    step.sql.push_back("ALTER TABLE " + sql_rel + " RENAME COLUMN " +
                       detail::quote_identifier(column) + " TO " +
                       detail::quote_identifier(to) + ";");
    step.why =
        "renaming a column is catalog-only; indexes, constraints and view "
        "definitions follow it by OID with no rebuild";
    step.detail["column"] = column;

    // The measured surprise, and the reason this is worth an intent kind at
    // all rather than a psql call.
    std::vector<std::string> reading;
    for (const auto& [name, v] : views.items()) {
      for (const auto& c : v.value("uses_columns", json::array())) {
        if (c.get<std::string>() == column) reading.push_back(name);
      }
    }
    if (!reading.empty()) {
      plan.warnings.push_back(
          detail::join(reading, ", ") + " read " + qualified + "." + column +
          " and will follow the rename, but each KEEPS ITS OWN OUTPUT NAME: "
          "the view definition becomes \"" + to + " AS " + column +
          "\" and anything selecting through the view still sees \"" + column +
          "\". Measured on 18.6. So this rename does not reach the "
          "application at all unless those views are changed too, with "
          "replace_view intents -- and nothing will error to tell you.");
    }
    return;
  }

  // rename_constraint
  const auto name = in.body.value("name", "");
  const json constraints = t.value("constraints", json::object());
  if (constraints.contains(to) && !constraints.contains(name)) {
    step.action = Action::kSatisfied;
    step.why = to + " already exists on " + qualified + " and " + name +
               " does not, so the rename has been applied";
    return;
  }
  if (!constraints.contains(name)) {
    step.action = Action::kConflict;
    step.why = "no constraint named " + name + " on " + qualified;
    plan.conflicts.push_back(step.why);
    return;
  }
  if (constraints.contains(to)) {
    step.action = Action::kConflict;
    step.why = to + " already exists on " + qualified;
    plan.conflicts.push_back("cannot rename " + name + " to " + to + " on " +
                             qualified + ": that name is taken.");
    return;
  }
  step.sql.push_back("ALTER TABLE " + sql_rel + " RENAME CONSTRAINT " +
                     detail::quote_identifier(name) + " TO " +
                     detail::quote_identifier(to) + ";");
  step.why = "renaming a constraint is catalog-only";
  step.detail["constraint"] = name;
  if (constraints[name].value("has_index", false)) {
    plan.warnings.push_back(
        "renaming constraint \"" + name + "\" also renames its backing index "
        "to \"" + to +
        "\" -- measured on 18.6. Anything naming the old index, a dashboard or "
        "an alert or a REINDEX script, stops matching, and PostgreSQL says "
        "nothing about it.");
  }
}

// --- attach_partition / detach_partition -----------------------------------
//
// Partition rotation is how time-series data is actually retired, and both
// halves carry a trap (spike S16, 18.6).
//
// ATTACH validates the candidate against the new bounds unless an existing
// CHECK constraint already proves it cannot violate them. Measured on 2M rows
// with the index build taken out of the comparison: 98.393 ms without a
// matching CHECK, 0.914 ms with one. 108x, and it scales with the partition.
//
// The index build is the reason that comparison needs care: any of the parent's
// partitioned indexes without a match on the candidate is BUILT during ATTACH,
// under AccessExclusiveLock on the candidate. A first measurement that left
// that in read as though the CHECK bought nothing.
//
// And a DEFAULT partition must be scanned on every ATTACH, to prove it holds no
// row belonging to the new bounds. That cost belongs to the default, so no
// CHECK on the candidate can avoid it: 165 ms with a 2M-row default present.
namespace detail {

// The same bounds rendered as a CHECK. This is the entire reason bounds are
// structured in the spec rather than given as a raw FOR VALUES clause: they
// have to come out in two syntaxes, and deriving the second from the first
// would mean parsing SQL in a header that must stay pure.
inline std::string bounds_as_check(const Intent& in, const std::string& key) {
  if (in.body.contains("from")) {
    return key + " >= " + in.body.value("from", "") + " AND " + key + " < " +
           in.body.value("to", "");
  }
  if (in.body.contains("values")) {
    std::vector<std::string> vs;
    for (const auto& v : in.body["values"]) vs.push_back(v.get<std::string>());
    return key + " IN (" + join(vs, ", ") + ")";
  }
  return {};  // DEFAULT has no bound to prove
}

inline std::string bounds_as_for_values(const Intent& in) {
  // Hash bounds come only from create_table's partition_of: attach_partition
  // does not accept them, because it derives a CHECK from the bound to avoid
  // the scan, and a hash bound has no such CHECK.
  if (in.body.contains("modulus")) {
    return "FOR VALUES WITH (MODULUS " + std::to_string(in.body.value("modulus", 1)) +
           ", REMAINDER " + std::to_string(in.body.value("remainder", 0)) + ")";
  }
  if (in.body.contains("from")) {
    return "FOR VALUES FROM (" + in.body.value("from", "") + ") TO (" +
           in.body.value("to", "") + ")";
  }
  if (in.body.contains("values")) {
    std::vector<std::string> vs;
    for (const auto& v : in.body["values"]) vs.push_back(v.get<std::string>());
    return "FOR VALUES IN (" + join(vs, ", ") + ")";
  }
  return "DEFAULT";
}

// "RANGE (at)" -> "at". Only a single-column key is handled; a composite one is
// refused rather than half-understood, because a CHECK derived from the first
// column alone would not prove what ATTACH needs and the scan would happen
// anyway -- silently, which is the worst of both.
inline std::string single_partition_key(const std::string& partkeydef) {
  const auto open = partkeydef.find('(');
  const auto close = partkeydef.rfind(')');
  if (open == std::string::npos || close == std::string::npos || close < open) {
    return {};
  }
  const std::string inner = partkeydef.substr(open + 1, close - open - 1);
  if (inner.find(',') != std::string::npos) return {};
  return inner;
}

}  // namespace detail

inline void plan_attach_partition(const Intent& in, const Observations& obs,
                                  Plan& plan, std::vector<Step>& out) {
  const auto parent = in.qualified_table();
  const auto& p = obs.table(parent);
  const auto child =
      in.body.value("schema", "") + "." + in.body.value("partition", "");
  const auto& c = obs.table(child);
  // Raw above for the observation lookups and the prose; quoted here for SQL.
  const auto sql_parent = detail::quote_qualified(parent);
  const auto sql_child = detail::quote_qualified(child);

  auto fail = [&](const std::string& why, const std::string& detail) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(detail);
    out.push_back(std::move(s));
  };

  if (!p.value("exists", false)) {
    fail(parent + " does not exist", parent + " does not exist");
    return;
  }
  if (p.value("kind", "") != "partitioned_table") {
    fail(parent + " is not partitioned",
         parent + " is a " + p.value("kind", std::string("relation")) +
             ", not a partitioned table, so nothing can be attached to it.");
    return;
  }
  if (!c.value("exists", false)) {
    fail(child + " does not exist",
         child + " does not exist. attach_partition adopts an existing table; "
                 "create it in an earlier intent.");
    return;
  }
  for (const auto& already : p.value("partitions", json::array())) {
    if (already.get<std::string>() == child) {
      Step s;
      s.kind = in.kind_name;
      s.action = Action::kSatisfied;
      s.why = child + " is already a partition of " + parent;
      out.push_back(std::move(s));
      return;
    }
  }

  const auto key = detail::single_partition_key(p.value("partition_key", ""));
  const auto check_expr = key.empty() ? std::string()
                                      : detail::bounds_as_check(in, key);
  const auto check_name = in.body.value("partition", "") + "_laswell_bound";

  auto emit = [&](TxnClass klass, std::string sql, const std::string& lock,
                  const std::string& why, bool own) {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = klass;
    s.sql.push_back(std::move(sql));
    s.lock = lock;
    s.why = why;
    s.own_transaction = own;
    out.push_back(std::move(s));
  };

  // Step 0: the parent's partitioned indexes the candidate does not match.
  //
  // ATTACH builds one on the candidate for each unmatched parent index, under
  // AccessExclusiveLock on the candidate -- and a pre-existing MATCHING index
  // is attached to the parent's instead, costing nothing. Measured: leaving
  // this in a comparison made a validated CHECK look like it bought nothing,
  // because the index build was the whole cost.
  //
  // Matched structurally -- method, columns, uniqueness, predicate -- not by
  // name and not by presence. A child index over the wrong columns satisfies
  // nothing, and reporting it as a match would be worse than saying nothing.
  auto shape_of = [](const json& ix) {
    std::vector<std::string> cols;
    for (const auto& col : ix.value("columns", json::array())) {
      cols.push_back(col.get<std::string>());
    }
    return ix.value("method", std::string("btree")) + "(" + detail::join(cols, ",") +
           ")" + (ix.value("is_unique", false) ? " unique" : "") +
           " where " + ix.value("predicate", std::string());
  };
  const json parent_indexes = p.value("indexes", json::object());
  const json child_indexes = c.value("indexes", json::object());
  std::set<std::string> child_shapes;
  for (const auto& [cname, cix] : child_indexes.items()) {
    (void)cname;
    child_shapes.insert(shape_of(cix));
  }
  std::vector<std::string> unmatched;
  for (const auto& [iname, pix] : parent_indexes.items()) {
    if (child_shapes.count(shape_of(pix)) == 0) unmatched.push_back(iname);
  }
  if (!unmatched.empty()) {
    plan.warnings.push_back(
        child + " has no index matching " + std::to_string(unmatched.size()) +
        " of " + parent + "'s partitioned index(es): " +
        detail::join(unmatched, ", ") +
        ". ATTACH builds each one on the candidate under AccessExclusiveLock, "
        "and on a large partition that is the dominant cost of the whole "
        "operation. Build them first with create_index intents on " + child +
        ": a matching index is ATTACHED to the parent's rather than rebuilt.");
  }

  // Steps 1 and 2: prove the bounds before ATTACH has to.
  if (key.empty()) {
    plan.warnings.push_back(
        parent + " has a composite or expression partition key (" +
        p.value("partition_key", std::string("unknown")) +
        "), which pg_laswell will not reduce to a CHECK. ATTACH therefore "
        "scans " + child +
        " in full under AccessExclusiveLock. Refusing to guess here is "
        "deliberate: a CHECK over part of the key would not prove what ATTACH "
        "needs, and the scan would happen anyway without anyone being told.");
  } else if (!check_expr.empty()) {
    // Resumed where an earlier attempt stopped: the bound check may be there
    // already, valid or not.
    const auto have = detail::constraint_state(c, check_name);
    if (have == detail::ConstraintState::kAbsent) {
      emit(TxnClass::kRequired,
           "ALTER TABLE " + sql_child + " ADD CONSTRAINT " + detail::quote_identifier(check_name) + " CHECK (" +
               check_expr + ") NOT VALID;",
           "AccessExclusiveLock on " + child + ", briefly; NOT VALID means no scan",
           "step 1 of 4: the CHECK is what lets ATTACH skip its scan, and adding "
           "it NOT VALID costs nothing",
           /*own=*/true);
    }
    if (have != detail::ConstraintState::kValid) {
      emit(TxnClass::kRequired,
           "ALTER TABLE " + sql_child + " VALIDATE CONSTRAINT " + detail::quote_identifier(check_name) + ";",
           "ShareUpdateExclusiveLock on " + child + " -- does NOT block reads or writes",
           "step 2 of 4: the scan happens here instead, under a lock the "
           "application survives. Measured: ATTACH without this took 98ms on 2M "
           "rows against 0.9ms with it",
           /*own=*/true);
      do_not_rehearse(out.back(), detail::kScanNotRehearsed, /*leaves_gap=*/false);
    }
  }

  emit(TxnClass::kRequired,
       "ALTER TABLE " + sql_parent + " ATTACH PARTITION " + sql_child + " " +
           detail::bounds_as_for_values(in) + ";",
       // Measured on 18.6: the DEFAULT partition is locked as the candidate is,
       // for the scan that proves it holds no row of the new bounds.
       "ShareUpdateExclusiveLock on " + parent +
           " -- other partitions keep serving -- and AccessExclusiveLock on " +
           child +
           (p.value("default_partition", json()).is_string()
                ? " and on the DEFAULT partition " +
                      p.value("default_partition", json()).get<std::string>() +
                      ", whose readers and writers wait while it is scanned"
                : ""),
       check_expr.empty()
           ? "step 3 of 4: attaching, with a full validation scan under the lock"
           : "step 3 of 4: attaching, now a catalog change because the "
             "validated CHECK already proves the bounds",
       /*own=*/true);
  // Not rehearsed either. In the dry run the CHECK was never validated, so the
  // ATTACH would scan the candidate itself -- and a DEFAULT partition is
  // scanned whatever the CHECK says, under AccessExclusiveLock on it. An
  // overlapping bound is found when the job reaches this step.
  do_not_rehearse(out.back(),
                  check_expr.empty() || p.value("default_partition", json()).is_string()
                      ? detail::kHeavyNotRehearsed
                      : detail::kNeedsTheScan,
                  /*leaves_gap=*/true);

  // Step 4: the CHECK is redundant once the partition bound enforces the same
  // thing, and a redundant constraint costs time on every insert forever.
  if (!check_expr.empty()) {
    emit(TxnClass::kRequired,
         "ALTER TABLE " + sql_child + " DROP CONSTRAINT " + detail::quote_identifier(check_name) + ";",
         "AccessExclusiveLock on " + child + ", briefly",
         "step 4 of 4: the partition bound now enforces what the CHECK did, "
         "and PostgreSQL evaluates both on every insert if it is left behind",
         /*own=*/true);
  }

  const auto deflt = p.value("default_partition", json());
  if (deflt.is_string()) {
    plan.warnings.push_back(
        parent + " has a DEFAULT partition (" + deflt.get<std::string>() +
        "), which ATTACH scans in full to prove it holds no row belonging to "
        "the new bounds. No CHECK on " + child +
        " avoids that -- the cost belongs to the default. Measured at 165ms "
        "with a 2M-row default against 0.9ms without one, and it grows with "
        "the default's size.");
  }
}

inline void plan_detach_partition(const Intent& in, const Observations& obs,
                                  Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto parent = in.qualified_table();
  const auto& p = obs.table(parent);
  const auto child =
      in.body.value("schema", "") + "." + in.body.value("partition", "");
  // Raw above for the observation lookups and the prose; quoted here for SQL.
  const auto sql_parent = detail::quote_qualified(parent);
  const auto sql_child = detail::quote_qualified(child);

  if (!p.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = parent + " does not exist";
    plan.conflicts.push_back(step.why);
    return;
  }

  // A partition left half-detached by an interrupted DETACH CONCURRENTLY is
  // still in pg_inherits and still reports relispartition; only
  // inhdetachpending says the cluster is mid-operation. Finishing it is the
  // only legal next move -- a fresh DETACH is refused.
  for (const auto& pending : p.value("detach_pending", json::array())) {
    if (pending.get<std::string>() != child) continue;
    step.txn_class = TxnClass::kForbidden;
    step.own_transaction = true;
    step.sql.push_back("ALTER TABLE " + sql_parent + " DETACH PARTITION " + sql_child +
                       " FINALIZE;");
    step.lock = "ShareUpdateExclusiveLock on " + parent;
    step.why =
        child + " is mid-detach: a previous DETACH CONCURRENTLY was "
                "interrupted, leaving it in pg_inherits with inhdetachpending "
                "set. FINALIZE is the only legal next step; a fresh DETACH is "
                "refused";
    step.detail["method"] = "finalize";
    return;
  }

  bool attached = false;
  for (const auto& already : p.value("partitions", json::array())) {
    if (already.get<std::string>() == child) attached = true;
  }
  if (!attached) {
    step.action = Action::kSatisfied;
    step.why = child + " is not a partition of " + parent;
    return;
  }

  const long long size = detail::table_data(obs, child, in).bytes;
  const int waiters = p.value("lock_waiters", 0);
  // Measured on 18.6: "cannot detach partitions concurrently when a default
  // partition exists". With a default, the plain form is the only one.
  const auto detach_default = p.value("default_partition", json());
  const bool has_default = detach_default.is_string();
  const bool concurrent_available = obs.server_version >= 140000 && !has_default;
  const bool small_and_quiet = size < (64LL << 20) && waiters == 0;

  if (concurrent_available && !small_and_quiet) {
    step.txn_class = TxnClass::kForbidden;
    step.own_transaction = true;
    step.sql.push_back("ALTER TABLE " + sql_parent + " DETACH PARTITION " + sql_child +
                       " CONCURRENTLY;");
    step.lock = "ShareUpdateExclusiveLock on " + parent +
                ", so the rest of the table keeps serving";
    step.why =
        "size " + detail::human_bytes(size) +
        (waiters > 0 ? " with " + std::to_string(waiters) + " lock waiter(s)"
                     : "") +
        ": a plain DETACH takes AccessExclusiveLock on the PARENT as well as "
        "the partition, which blocks every query against every partition. "
        "CONCURRENTLY does not -- and it cannot run inside a transaction "
        "block, which is why this step owns its own";
    step.detail["method"] = "concurrent";
    plan.warnings.push_back(
        "DETACH ... CONCURRENTLY on " + child +
        " cannot be rolled back with the rest of a transaction, and an "
        "interruption leaves the partition half-detached (inhdetachpending). "
        "That state is recoverable -- re-running this intent emits FINALIZE -- "
        "but until it is finished the partition is neither in nor out.");
    return;
  }

  step.txn_class = TxnClass::kRequired;
  step.own_transaction = true;
  step.sql.push_back("ALTER TABLE " + sql_parent + " DETACH PARTITION " + sql_child + ";");
  // Measured on 18.6: the DEFAULT partition is locked the same way.
  step.lock = "AccessExclusiveLock on " + parent + " AND on " + child +
              (has_default && detach_default.get<std::string>() != child
                   ? " AND on the DEFAULT partition " + detach_default.get<std::string>()
                   : "");
  step.why =
      concurrent_available
          ? "size " + detail::human_bytes(size) +
                " < 64 MiB and nothing queued: a plain detach is a brief "
                "catalog change, and CONCURRENTLY costs an extra transaction "
                "and a recoverable-but-awkward intermediate state for nothing"
          : has_default
                ? parent + " has a DEFAULT partition, and PostgreSQL refuses "
                           "DETACH ... CONCURRENTLY beside one, so the exclusive "
                           "lock on the parent is unavoidable -- it blocks every "
                           "query against every partition while it is held"
          : "PostgreSQL " + std::to_string(obs.server_version) +
                " has no DETACH ... CONCURRENTLY (it arrived in 14), so the "
                "exclusive lock on the parent is unavoidable -- it blocks "
                "every query against every partition while it is held";
  step.detail["method"] = "plain";
  if (has_default && obs.server_version >= 140000 && !small_and_quiet) {
    plan.warnings.push_back(
        "detaching " + child + " (" + detail::human_bytes(size) +
        (waiters > 0 ? ", " + std::to_string(waiters) + " lock waiter(s)" : "") +
        ") takes AccessExclusiveLock on " + parent +
        " and blocks queries against EVERY partition: the DEFAULT partition " +
        detach_default.get<std::string>() +
        " rules out DETACH ... CONCURRENTLY. Schedule it for a quiet window.");
  }
  if (obs.server_version < 140000) {
    plan.warnings.push_back(
        "this server is older than PostgreSQL 14, so detaching " + child +
        " takes AccessExclusiveLock on " + parent +
        " and blocks queries against EVERY partition, not just this one.");
  }
}

// --- add_unique_constraint / add_primary_key -------------------------------
//
// Both are backed by a unique index, so both are planned through one, and the
// decision is which route builds it (spike S15, 18.6).
//
// Plain ADD CONSTRAINT ... UNIQUE takes AccessExclusiveLock AND ShareLock and
// builds the index while holding them. The two-step route -- CREATE UNIQUE
// INDEX CONCURRENTLY, then ADD CONSTRAINT ... USING INDEX -- still takes
// AccessExclusiveLock. Stated precisely, because the usual claim is wrong: it
// does not avoid the lock, it avoids the index BUILD under the lock. Same lock
// level, duration different by orders of magnitude.
//
// Two measured behaviours shape the emitted SQL. USING INDEX renames the index
// to the constraint name, so the index is named after the constraint from the
// start and the rename becomes a no-op rather than a surprise. And ADD PRIMARY
// KEY sets attnotnull itself, verifying it with a full scan under the exclusive
// lock: 75ms on 2M rows nullable versus 0.6ms already NOT NULL. So a primary
// key over a nullable column runs the set_not_null recipe first -- which exists
// precisely to do that scan under a lock that does not block the application.
// A unique constraint or primary key on a PARTITIONED table.
//
// The table holds no rows; its partitions do, and neither way core adds such a
// constraint elsewhere works here. One ADD CONSTRAINT builds a unique index on
// every partition under AccessExclusiveLock on the parent, which stops every
// query on every partition for the whole of it. And the concurrent recipe
// starts with CREATE UNIQUE INDEX CONCURRENTLY on the parent, which PostgreSQL
// refuses ("cannot create index on partitioned table concurrently") -- in the
// job, because the dry run cannot run it. Both were planned.
//
// Measured on 18.6, the recipe PostgreSQL's own documentation gives:
//   1. ALTER TABLE ONLY <parent> ADD CONSTRAINT ...: AccessExclusiveLock on the
//      parent for a catalog change. Its index is INVALID and holds nothing.
//   2. per partition: CREATE UNIQUE INDEX CONCURRENTLY, then ADD CONSTRAINT ...
//      USING INDEX on the partition (AccessExclusiveLock on that partition,
//      briefly) -- required: an index that backs no constraint is refused at
//      the next step ("belongs to a constraint in table ... but no constraint
//      exists for index ...") -- then ALTER INDEX <parent's> ATTACH PARTITION.
//   3. the parent's index is valid when the last partition's is attached, and
//      a partition created meanwhile gets the constraint by itself.
//
// Every state on the way is in the reading (catalog.h, partition_parts), so a
// recipe that stopped -- a duplicate found in the fifth partition -- resumes at
// that partition when the specification is applied again.
inline void plan_unique_on_partitions(const Intent& in, const json& t, bool primary,
                                      const std::string& name,
                                      const std::vector<std::string>& columns,
                                      const std::vector<std::string>& quoted_columns,
                                      Plan& plan, std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const std::string kind_sql = primary ? "PRIMARY KEY" : "UNIQUE";
  const std::string quoted_cols = detail::join(quoted_columns, ", ");
  auto fail = [&](const std::string& why, const std::string& said) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(said);
    out.push_back(std::move(s));
  };
  auto emit = [&](TxnClass klass, std::vector<std::string> sql, const std::string& lock,
                  const std::string& why) -> Step& {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = klass;
    s.own_transaction = true;
    s.sql = std::move(sql);
    s.lock = lock;
    s.why = why;
    s.detail["constraint"] = name;
    out.push_back(std::move(s));
    return out.back();
  };

  const auto partkey = t.value("partition_key", std::string());
  const auto key = detail::partition_key_columns(partkey);
  if (key.empty()) {
    fail("the partition key of " + qualified + " is an expression",
         qualified + " is partitioned by " + partkey + ", and PostgreSQL allows no " +
             (primary ? "primary key" : "unique constraint") +
             " on a table whose partition key includes an expression.");
    return;
  }
  for (const auto& k : key) {
    if (std::find(columns.begin(), columns.end(), k) != columns.end()) continue;
    fail("the key does not contain the partition column " + k,
         "\"" + name + "\" on " + qualified + ": the key (" + detail::join(columns, ", ") +
             ") does not contain " + k + ", and " + qualified + " is partitioned by " +
             partkey + ". PostgreSQL: \"unique constraint on partitioned table must "
             "include all partitioning columns\". Add " + k + " to the key.");
    return;
  }

  const json parts = t.value("partition_parts", json::array());
  struct Part { std::string relation, index; json ix; };
  std::vector<Part> todo;
  for (const auto& p : parts) {
    const auto relation = p.value("relation", "");
    if (p.value("partitioned", false)) {
      fail(relation + " is itself partitioned",
           "\"" + name + "\" on " + qualified + ": its partition " + relation +
               " is itself partitioned, so no index can be built on it "
               "concurrently either. The recipe would have to descend into its "
               "partitions, which pg_laswell does not plan yet; add the constraint "
               "by hand, partition by partition, as PostgreSQL's documentation of "
               "partitioned tables describes.");
      return;
    }
    const auto bare = relation.substr(relation.find('.') + 1);
    const auto child = bare + "_" + name;
    if (child.size() > 63) {
      fail("a per-partition constraint name would exceed 63 bytes",
           "the constraint on " + relation + " would be named \"" + child +
               "\", which PostgreSQL would truncate at 63 bytes -- and a truncated name "
               "is not deterministic, so a resumed recipe could not find what it built. "
               "Use a shorter constraint name.");
      return;
    }
    const json ix = p.value("indexes", json::object()).value(child, json());
    if (ix.is_object() && ix.value("valid", false) && !ix.value("unique", false)) {
      fail("\"" + child + "\" exists and is not unique",
           "an index named \"" + child + "\" already exists on " + relation +
               " and is not unique, so it cannot back \"" + name +
               "\". Drop or rename it in an earlier intent.");
      return;
    }
    todo.push_back({relation, child, ix});
  }

  // No partitions: nothing to build on, and one statement on the parent is a
  // catalog change that is valid at once.
  if (todo.empty()) {
    auto& s = emit(TxnClass::kRequired,
                   {"ALTER TABLE " + sql_rel + " ADD CONSTRAINT " +
                    detail::quote_identifier(name) + " " + kind_sql + " (" + quoted_cols + ");"},
                   "AccessExclusiveLock on " + qualified + ", briefly: it has no partitions",
                   qualified + " is partitioned and has no partitions yet, so the "
                   "constraint is a catalog change; each partition created later gets it");
    weaker_lock_first(s, {sql_rel});
    return;
  }

  const bool parent_there = t.value("constraints", json::object()).contains(name);
  if (!parent_there) {
    auto& s = emit(TxnClass::kRequired,
                   {"ALTER TABLE ONLY " + sql_rel + " ADD CONSTRAINT " +
                    detail::quote_identifier(name) + " " + kind_sql + " (" + quoted_cols + ");"},
                   "AccessExclusiveLock on " + qualified +
                       " alone, briefly -- no partition is locked or read",
                   "ON ONLY the parent the constraint is a catalog entry whose index holds "
                   "nothing, so this scans nothing. It stays INVALID until every "
                   "partition's index is attached, and a partition created meanwhile "
                   "gets the constraint by itself");
    // ONLY here too: without it LOCK TABLE takes every partition as well.
    weaker_lock_first(s, {"ONLY " + sql_rel});
  }

  std::size_t n = 0;
  for (const auto& p : todo) {
    ++n;
    const auto sql_part = detail::quote_qualified(p.relation);
    const auto schema = p.relation.substr(0, p.relation.find('.'));
    const auto sql_index = detail::quote_identifier(schema) + "." +
                           detail::quote_identifier(p.index);
    const std::string of = "partition " + std::to_string(n) + " of " +
                           std::to_string(todo.size()) + " (" + p.relation + ")";
    const bool built = p.ix.is_object() && p.ix.value("valid", false);
    if (!built) {
      std::vector<std::string> sql;
      // An index left INVALID by a build that found a duplicate, or was
      // interrupted: it is dropped and built again.
      if (p.ix.is_object()) sql.push_back("DROP INDEX CONCURRENTLY " + sql_index + ";");
      sql.push_back("CREATE UNIQUE INDEX CONCURRENTLY " + detail::quote_identifier(p.index) +
                    " ON " + sql_part + " (" + quoted_cols + ");");
      auto& s = emit(TxnClass::kForbidden, std::move(sql),
                     "ShareUpdateExclusiveLock on " + p.relation + " -- reads and writes continue",
                     of + ": the index is built concurrently on the partition itself, "
                     "because CREATE INDEX CONCURRENTLY is refused on the parent");
      s.detail["partition"] = p.relation;
      s.detail["index"] = p.index;
      s.detail["schema"] = schema;
      if (p.ix.is_object()) s.detail["recovering_invalid_index"] = true;
    }
    const bool adopted = built && p.ix.value("constraint", json()).is_string();
    if (!adopted) {
      auto& s = emit(TxnClass::kRequired,
                     {"ALTER TABLE " + sql_part + " ADD CONSTRAINT " +
                      detail::quote_identifier(p.index) + " " + kind_sql + " USING INDEX " +
                      detail::quote_identifier(p.index) + ";"},
                     "AccessExclusiveLock on " + p.relation +
                         ", briefly: no build and no scan under it",
                     of + ": the index becomes the partition's own constraint, without "
                     "which PostgreSQL will not attach it to the parent's");
      weaker_lock_first(s, {sql_part});
      s.detail["partition"] = p.relation;
    }
    const auto attached = p.ix.is_object() ? p.ix.value("attached_to", json()) : json();
    if (!(built && attached.is_string() && attached.get<std::string>() == name)) {
      const auto parent_schema = qualified.substr(0, qualified.find('.'));
      auto& s = emit(TxnClass::kRequired,
                     {"ALTER INDEX " + detail::quote_identifier(parent_schema) + "." +
                      detail::quote_identifier(name) + " ATTACH PARTITION " + sql_index + ";"},
                     "AccessExclusiveLock on the partition's index and "
                     "ShareUpdateExclusiveLock on the parent's, briefly",
                     of + ": attached; the constraint on " + qualified +
                         " becomes valid when the last partition's is");
      s.detail["partition"] = p.relation;
    }
  }

  Step verify;
  verify.kind = "verify_index_valid";
  verify.txn_class = TxnClass::kOptional;
  verify.lock = "none (catalog read)";
  verify.why = "a partitioned constraint missing even one partition's index exists, is "
               "INVALID, and enforces nothing across partitions -- and nothing else "
               "would say so";
  verify.detail = json{{"schema", qualified.substr(0, qualified.find('.'))}, {"index", name}};
  out.push_back(std::move(verify));

  plan.warnings.push_back(
      "there is no NOT VALID form for a unique constraint, so each partition's index "
      "build IS the validation. If (" + quoted_cols + ") holds duplicates in a partition "
      "its build fails and leaves an INVALID index there, with the constraint on " +
      qualified + " added and not yet valid. Remove the duplicates and apply the "
      "specification again: it drops that index, builds it again, and carries on "
      "from that partition.");
}

namespace detail {
// A constraint only ADD CONSTRAINT can build: a key with a period, or an
// exclusion constraint. Both are a GiST index and neither has another way in.
// Measured on 18.6, 2 million rows: 20.8 s under AccessExclusiveLock for
// either; NOT VALID is refused ("EXCLUDE constraints cannot be marked NOT
// VALID", "UNIQUE constraints cannot be marked NOT VALID"); and an index built
// concurrently beforehand cannot be adopted, because GiST has no unique
// indexes ("is not a unique index").
struct LockedBuild {
  std::string name;                       // the constraint
  std::string clause;                     // PRIMARY KEY (...), UNIQUE (...), EXCLUDE ...
  std::string what;                       // for sentences: "primary key with a period"
  std::vector<std::string> equal_columns; // compared with "=": what a partition key must be among
  std::vector<std::string> index_columns; // every plain column the index covers
  bool gist = true;
};
}  // namespace detail

// The same constraint on a partitioned table, a partition at a time. ON ONLY
// the parent it is a catalog entry over an index that holds nothing; each
// partition then builds its own under AccessExclusiveLock on that partition
// alone, and is attached. Measured on 18.6 for both forms: the parent's index
// turns valid when the last partition's is attached. It is the shape the
// unique recipe has, without the concurrent build that GiST constraints have
// no use for.
inline void plan_locked_build_on_partitions(const Intent& in, const json& t,
                                            const detail::LockedBuild& c, bool rehearse,
                                            Plan& plan, std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  auto fail = [&](const std::string& why, const std::string& said) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(said);
    out.push_back(std::move(s));
  };
  auto emit = [&](std::vector<std::string> sql, const std::string& lock,
                  const std::string& why) -> Step& {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = TxnClass::kRequired;
    s.own_transaction = true;
    s.sql = std::move(sql);
    s.lock = lock;
    s.why = why;
    s.detail["constraint"] = c.name;
    out.push_back(std::move(s));
    return out.back();
  };

  const auto partkey = t.value("partition_key", std::string());
  const auto key = detail::partition_key_columns(partkey);
  if (key.empty()) {
    fail("the partition key of " + qualified + " is an expression",
         qualified + " is partitioned by " + partkey + ", and PostgreSQL allows no " +
             c.what + " on a table whose partition key includes an expression.");
    return;
  }
  for (const auto& k : key) {
    if (std::find(c.equal_columns.begin(), c.equal_columns.end(), k) != c.equal_columns.end()) {
      continue;
    }
    fail("the constraint does not compare the partition column " + k + " for equality",
         "\"" + c.name + "\" on " + qualified + ": " + qualified + " is partitioned by " +
             partkey + ", and the " + c.what + " does not have " + k +
             " among the columns it compares with \"=\" (" +
             detail::join(c.equal_columns, ", ") + "). PostgreSQL: \"unique constraint on "
             "partitioned table must include all partitioning columns\", and \"cannot match "
             "partition key to index ... using non-equal operator\" where it is there with "
             "another operator. Add " + k + " to it, compared with \"=\".");
    return;
  }

  const json parts = t.value("partition_parts", json::array());
  struct Part { std::string relation, child; json ix; };
  std::vector<Part> todo;
  for (const auto& p : parts) {
    const auto relation = p.value("relation", "");
    if (p.value("partitioned", false)) {
      fail(relation + " is itself partitioned",
           "\"" + c.name + "\" on " + qualified + ": its partition " + relation +
               " is itself partitioned. The recipe would have to descend into its "
               "partitions, which pg_laswell does not plan yet; add the constraint by "
               "hand, partition by partition.");
      return;
    }
    const auto bare = relation.substr(relation.find('.') + 1);
    const auto child = bare + "_" + c.name;
    if (child.size() > 63) {
      fail("a per-partition constraint name would exceed 63 bytes",
           "the constraint on " + relation + " would be named \"" + child +
               "\", which PostgreSQL would truncate at 63 bytes -- and a truncated name "
               "is not deterministic, so a resumed recipe could not find what it built. "
               "Use a shorter constraint name.");
      return;
    }
    const json ix = p.value("indexes", json::object()).value(child, json());
    if (ix.is_object() && !ix.value("constraint", json()).is_string()) {
      fail("\"" + child + "\" exists and backs no constraint",
           "an index named \"" + child + "\" already exists on " + relation +
               " and is not a constraint's, so the constraint the recipe adds there "
               "could not take that name. Drop or rename it in an earlier intent.");
      return;
    }
    todo.push_back({relation, child, ix});
  }

  if (todo.empty()) {
    emit({"ALTER TABLE " + sql_rel + " ADD CONSTRAINT " + detail::quote_identifier(c.name) +
          " " + c.clause + ";"},
         "AccessExclusiveLock on " + qualified + ", briefly: it has no partitions",
         qualified + " is partitioned and has no partitions yet, so the constraint is a "
         "catalog change; each partition created later gets it");
    return;
  }

  if (!t.value("constraints", json::object()).contains(c.name)) {
    auto& s = emit({"ALTER TABLE ONLY " + sql_rel + " ADD CONSTRAINT " +
                    detail::quote_identifier(c.name) + " " + c.clause + ";"},
                   "AccessExclusiveLock on " + qualified +
                       " alone, briefly -- no partition is locked or read",
                   "ON ONLY the parent the constraint is a catalog entry whose index holds "
                   "nothing, so this builds nothing. It stays INVALID until every "
                   "partition's index is attached, and a partition created meanwhile gets "
                   "the constraint by itself");
    // ONLY here too: without it LOCK TABLE takes every partition as well.
    weaker_lock_first(s, {"ONLY " + sql_rel});
  }

  const auto parent_schema = qualified.substr(0, qualified.find('.'));
  std::size_t n = 0;
  for (const auto& p : todo) {
    ++n;
    const auto sql_part = detail::quote_qualified(p.relation);
    const auto schema = p.relation.substr(0, p.relation.find('.'));
    const std::string of = "partition " + std::to_string(n) + " of " +
                           std::to_string(todo.size()) + " (" + p.relation + ")";
    const bool built = p.ix.is_object();
    if (!built) {
      auto& s = emit({"ALTER TABLE " + sql_part + " ADD CONSTRAINT " +
                      detail::quote_identifier(p.child) + " " + c.clause + ";"},
                     "AccessExclusiveLock on " + p.relation +
                         " for the whole of its index build; the other partitions are "
                         "not locked",
                     of + ": the index is built on the partition itself, under its own "
                     "lock, because there is no way to build it without one -- so one "
                     "partition waits at a time and not the whole table");
      weaker_lock_first(s, {sql_part});
      s.detail["partition"] = p.relation;
      if (!rehearse) do_not_rehearse(s, detail::kHeavyNotRehearsed, /*leaves_gap=*/true);
    }
    const auto attached = built ? p.ix.value("attached_to", json()) : json();
    if (!(attached.is_string() && attached.get<std::string>() == c.name)) {
      auto& s = emit({"ALTER INDEX " + detail::quote_identifier(parent_schema) + "." +
                      detail::quote_identifier(c.name) + " ATTACH PARTITION " +
                      detail::quote_identifier(schema) + "." +
                      detail::quote_identifier(p.child) + ";"},
                     "AccessExclusiveLock on the partition's index and "
                     "ShareUpdateExclusiveLock on the parent's, briefly",
                     of + ": attached; the constraint on " + qualified +
                         " becomes valid when the last partition's is");
      s.detail["partition"] = p.relation;
    }
  }

  Step verify;
  verify.kind = "verify_index_valid";
  verify.txn_class = TxnClass::kOptional;
  verify.lock = "none (catalog read)";
  verify.why = "a partitioned constraint missing even one partition's index exists, is "
               "INVALID, and enforces nothing across partitions -- and nothing else "
               "would say so";
  verify.detail = json{{"schema", parent_schema}, {"index", c.name}};
  out.push_back(std::move(verify));

  plan.warnings.push_back(
      "a " + c.what + " has no NOT VALID form and no index that can be built beforehand, "
      "so each partition of " + qualified + " is locked against reads and writes while "
      "its own index builds -- one partition at a time, " + std::to_string(todo.size()) +
      " in all. If a partition holds rows that conflict its step fails there, with the "
      "constraint on " + qualified + " added and not yet valid; remove the conflict and "
      "apply the specification again, and it carries on from that partition.");
}

// What both forms share once the intent's own checks are done: can GiST index
// these columns, is the table partitioned, and how much is locked for how long.
inline void plan_locked_build(const Intent& in, const Observations& obs, const json& t,
                              const detail::LockedBuild& c, Plan& plan,
                              std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  auto fail = [&](const std::string& why, const std::string& said) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(said);
    out.push_back(std::move(s));
  };

  // Measured on 18.6 without btree_gist: "data type bigint has no default
  // operator class for access method gist". Read from the catalog, so a type
  // with a class of its own (inet, a range, a geometric type) is not refused.
  if (c.gist) {
    const json cols = t.value("columns", json::object());
    const bool have_btree_gist = obs.object("extension:btree_gist").value("exists", false);
    for (const auto& col : c.index_columns) {
      if (!cols.contains(col) || !cols[col].contains("gist_opclass")) continue;
      if (cols[col].value("gist_opclass", false)) continue;
      if (cols[col].value("type_kind", "") != "b") continue;
      const auto type = cols[col].value("type", "");
      fail("GiST has no operator class for " + qualified + "." + col,
           "\"" + c.name + "\" on " + qualified + ": a " + c.what +
               " is a GiST index, and GiST has no default operator class for " + col +
               " (" + type + ")." +
               (have_btree_gist
                    ? " btree_gist is installed and does not cover that type."
                    : " The extension btree_gist supplies them for integers, text, "
                      "dates, uuid and the like, and it is not installed: add a "
                      "create_extension intent for btree_gist before this one."));
      return;
    }
  }

  const auto data = detail::table_data(obs, qualified, in);
  const int waiters = t.value("lock_waiters", 0);
  const bool small_and_quiet = data.bytes < (64LL << 20) && waiters == 0;

  if (t.value("kind", "") == "partitioned_table") {
    plan_locked_build_on_partitions(in, t, c, small_and_quiet, plan, out);
    return;
  }

  std::string traits_by;
  const auto traits = index_traits(obs, qualified, in, traits_by);
  const std::string scope =
      traits.answered && !traits.scope.empty() ? traits.scope : qualified;

  Step s;
  s.kind = in.kind_name;
  s.txn_class = TxnClass::kRequired;
  s.own_transaction = !small_and_quiet;
  s.sql = {"ALTER TABLE " + sql_rel + " ADD CONSTRAINT " + detail::quote_identifier(c.name) +
           " " + c.clause + ";"};
  s.lock = "AccessExclusiveLock on " + scope + " for the whole of the index build";
  s.why = "a " + c.what + " is built by this statement and no other: there is no NOT "
          "VALID form and no index that can be built beforehand and adopted. " +
          detail::human_bytes(data.bytes) + " to index" +
          (small_and_quiet ? ", which is brief" : "");
  s.detail["constraint"] = c.name;
  if (!small_and_quiet) {
    do_not_rehearse(s, detail::kHeavyNotRehearsed, /*leaves_gap=*/true);
    plan.warnings.push_back(
        "\"" + c.name + "\" on " + qualified + " is added in one statement that holds "
        "AccessExclusiveLock on " + scope + " while a GiST index is built over " +
        detail::human_bytes(data.bytes) +
        (waiters > 0 ? ", with sessions already waiting on the table" : "") +
        ": every reader and writer queues for the whole build. PostgreSQL offers no "
        "other way to add a " + c.what + " to a table that has rows -- measured on 18.6 "
        "at 20.8 s for 2 million rows -- so schedule it for a window, or partition the "
        "table, where it is done a partition at a time.");
  }
  out.push_back(std::move(s));
}

inline void plan_unique_like(const Intent& in, const Observations& obs,
                             Plan& plan, std::vector<Step>& out) {
  const bool primary = in.kind == IntentKind::kAddPrimaryKey;
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto name = in.body.value("name", "");
  std::vector<std::string> columns;
  for (const auto& c : in.body.value("columns", json::array())) {
    columns.push_back(c.get<std::string>());
  }
  // Two lists, deliberately. `columns` is compared against the catalog's own
  // column names -- which arrive unquoted -- so quoting it in place would make
  // every equivalence check compare unequal things, which is the very failure
  // require_identifier's comment warns about. `quoted_columns` is the one that
  // reaches SQL.
  std::vector<std::string> quoted_columns;
  for (const auto& c : columns) quoted_columns.push_back(detail::quote_identifier(c));

  auto fail = [&](const std::string& why, const std::string& detail) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(detail);
    out.push_back(std::move(s));
  };

  if (!t.value("exists", false)) {
    fail(qualified + " does not exist", qualified + " does not exist");
    return;
  }
  const json cols = t.value("columns", json::object());
  for (const auto& c : columns) {
    if (!cols.contains(c)) {
      fail(qualified + "." + c + " does not exist",
           qualified + "." + c + " does not exist, so no constraint can cover it");
      return;
    }
  }

  const json constraints = t.value("constraints", json::object());
  // On a partitioned table the constraint can be there and unfinished: added
  // on the parent alone, its index INVALID until every partition's is attached.
  // That is a recipe to resume, not a constraint that is present.
  const bool partitioned = t.value("kind", "") == "partitioned_table";
  const bool unfinished =
      partitioned && constraints.contains(name) &&
      constraints[name].value("type", "") == (primary ? "p" : "u") &&
      !t.value("indexes", json::object()).value(name, json::object()).value("is_valid", true);
  if (constraints.contains(name) && !unfinished) {
    const auto type = constraints[name].value("type", "");
    if (type == (primary ? "p" : "u")) {
      Step s;
      s.kind = in.kind_name;
      s.action = Action::kSatisfied;
      s.why = name + " is already present on " + qualified;
      out.push_back(std::move(s));
      return;
    }
    fail(name + " exists as a different constraint type",
         name + " already exists on " + qualified + " as contype '" + type +
             "', not as " + (primary ? "a primary key" : "a unique constraint") +
             ". Drop it in an earlier intent if it is to be replaced.");
    return;
  }
  if (primary && !unfinished) {
    for (const auto& [cname, c] : constraints.items()) {
      if (c.value("type", "") == "p") {
        fail(qualified + " already has a primary key",
             qualified + " already has primary key \"" + cname +
                 "\". A table has at most one; drop that constraint in an "
                 "earlier intent before adding another.");
        return;
      }
    }
  }

  // A primary key sets NOT NULL itself, and pays for it with a scan under
  // AccessExclusiveLock. Run the recipe that does that scan under a lock the
  // application survives, rather than letting ADD PRIMARY KEY do it the
  // expensive way.
  bool key_was_nullable = false;
  if (primary) {
    for (const auto& c : columns) {
      if (cols[c].value("not_null", false)) continue;
      key_was_nullable = true;
      Intent nn;
      nn.kind = IntentKind::kSetNotNull;
      nn.kind_name = "set_not_null";
      nn.ordinal = in.ordinal;
      nn.body = json{{"schema", in.body.value("schema", "")},
                     {"table", in.body.value("table", "")},
                     {"column", c}};
      plan_set_not_null(nn, obs, plan, out);
      plan.warnings.push_back(
          qualified + "." + c +
          " is nullable, and a primary key makes it NOT NULL either way. The "
          "plan does that first through the NOT VALID check recipe, because "
          "letting ADD PRIMARY KEY do it costs a full scan under "
          "AccessExclusiveLock -- measured at 75ms on 2M rows against 0.6ms "
          "when the column is already NOT NULL, and it grows with the table.");
    }
  }

  // A key with a period is not a unique index at all but a GiST one, built
  // only by the statement that adds the constraint.
  if (in.body.value("without_overlaps", false)) {
    const auto& period = columns.back();
    const auto kind_of = cols[period].value("type_kind", std::string("r"));
    if (kind_of != "r" && kind_of != "m") {
      fail(qualified + "." + period + " is not a range",
           "\"" + name + "\" on " + qualified + ": without_overlaps makes the last column, " +
               period + ", the period, and it is " + cols[period].value("type", "") +
               ". PostgreSQL: \"column in WITHOUT OVERLAPS is not a range or multirange "
               "type\". Two columns that hold a start and an end are not a period until "
               "they are one range column.");
      return;
    }
    detail::LockedBuild c;
    c.name = name;
    c.what = std::string(primary ? "primary key" : "unique constraint") + " with a period";
    std::vector<std::string> q = quoted_columns;
    q.back() += " WITHOUT OVERLAPS";
    c.clause = std::string(primary ? "PRIMARY KEY" : "UNIQUE") + " (" + detail::join(q, ", ") + ")";
    c.equal_columns.assign(columns.begin(), columns.end() - 1);
    c.index_columns = columns;
    plan_locked_build(in, obs, t, c, plan, out);
    return;
  }

  if (partitioned) {
    plan_unique_on_partitions(in, t, primary, name, columns, quoted_columns, plan, out);
    return;
  }

  // An existing valid unique index over exactly these columns is the whole
  // build, already paid for.
  std::string backing;
  const json indexes = t.value("indexes", json::object());
  for (const auto& [iname, ix] : indexes.items()) {
    if (!ix.value("is_valid", false) || !ix.value("is_unique", false)) continue;
    if (ix.value("has_expressions", false)) continue;
    if (!ix.value("predicate", std::string()).empty()) continue;
    std::vector<std::string> icols;
    for (const auto& c : ix.value("columns", json::array())) {
      icols.push_back(c.get<std::string>());
    }
    if (icols == columns) { backing = iname; break; }
  }

  long long size = table_size_bytes(t);
  const int waiters = t.value("lock_waiters", 0);
  // Where a module says no concurrent build is possible (a hypertable), the
  // CIC + USING INDEX recipe below cannot run at all -- so the one statement
  // is the only way, whatever the size, and the size it states is the
  // module's, because the parent's own relpages says 0.
  std::string traits_by;
  const auto traits = index_traits(obs, qualified, in, traits_by);
  if (traits.answered && traits.size_bytes >= 0) size = traits.size_bytes;
  const bool no_concurrent = traits.answered && !traits.concurrent;
  const bool small_and_quiet = (size < (64LL << 20) && waiters == 0) || no_concurrent;
  if (no_concurrent && !(size < (64LL << 20) && waiters == 0)) {
    plan.warnings.push_back(
        "the constraint on " + qualified + " is added in one statement although "
        "the data is " + detail::human_bytes(size) +
        (waiters > 0 ? " and sessions are waiting" : "") + ": " + traits_by +
        " allows no concurrent index build here, so AccessExclusiveLock is held on " +
        (traits.scope.empty() ? qualified : traits.scope) +
        " while the unique index builds. Schedule it for a quiet window.");
  }

  auto emit = [&](TxnClass klass, std::vector<std::string> sql,
                  const std::string& lock, const std::string& why, bool own) {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = klass;
    s.sql = std::move(sql);
    s.lock = lock;
    s.why = why;
    s.own_transaction = own;
    s.detail["constraint"] = name;
    out.push_back(std::move(s));
  };

  const std::string kind_sql = primary ? "PRIMARY KEY" : "UNIQUE";
  const std::string quoted_cols = detail::join(quoted_columns, ", ");

  if (!backing.empty()) {
    if (backing != name) {
      plan.warnings.push_back(
          "ADD CONSTRAINT ... USING INDEX renames the index: \"" + backing +
          "\" becomes \"" + name +
          "\". Anything naming the old index -- a dashboard, an alert, a "
          "REINDEX script -- stops matching, and PostgreSQL reports it only as "
          "a NOTICE.");
    }
    emit(TxnClass::kRequired,
         {"ALTER TABLE " + sql_rel + " ADD CONSTRAINT " + detail::quote_identifier(name) + " " +
          kind_sql + " USING INDEX " + detail::quote_identifier(backing) + ";"},
         "AccessExclusiveLock on " + qualified + ", but with no index build "
         "and no scan under it",
         "index \"" + backing + "\" already covers (" + quoted_cols +
             ") and is valid and unique, so the constraint is a catalog change "
             "over a build that is already paid for",
         /*own=*/true);
    // The SET NOT NULL composed above is not rehearsed, so in the dry run the
    // column is still nullable and the primary key would scan for it itself.
    if (key_was_nullable) {
      do_not_rehearse(out.back(), detail::kNeedsTheScan, /*leaves_gap=*/true);
    }
    return;
  }

  if (small_and_quiet) {
    emit(TxnClass::kOptional,
         {"ALTER TABLE " + sql_rel + " ADD CONSTRAINT " + detail::quote_identifier(name) + " " +
          kind_sql + " (" + quoted_cols + ");"},
         "AccessExclusiveLock and ShareLock on " + qualified +
             " while the index builds",
         "size " + detail::human_bytes(size) +
             " < 64 MiB and no lock waiters, so one statement is briefer than "
             "a concurrent build plus a second exclusive lock",
         /*own=*/false);
    // One statement of any size, because the module allows no concurrent
    // build: the index builds under AccessExclusiveLock, in the dry run too.
    if (no_concurrent && !(size < (64LL << 20) && waiters == 0)) {
      do_not_rehearse(out.back(), detail::kHeavyNotRehearsed, /*leaves_gap=*/true);
    }
    return;
  }

  // The index is named after the constraint deliberately: USING INDEX renames
  // it to that name anyway, so naming it so from the start turns a surprise
  // into a no-op.
  emit(TxnClass::kForbidden,
       {"CREATE UNIQUE INDEX CONCURRENTLY " + detail::quote_identifier(name) + " ON " + sql_rel +
        " (" + quoted_cols + ");"},
       "ShareUpdateExclusiveLock -- does NOT block reads or writes",
       "size " + detail::human_bytes(size) +
           (waiters > 0 ? " with " + std::to_string(waiters) + " lock waiter(s)"
                        : "") +
           ": step 1 of 2, build the index without blocking the application. "
           "It is named after the constraint because USING INDEX would rename "
           "it to that anyway",
       /*own=*/true);
  emit(TxnClass::kRequired,
       {"ALTER TABLE " + sql_rel + " ADD CONSTRAINT " + detail::quote_identifier(name) + " " +
        kind_sql + " USING INDEX " + detail::quote_identifier(name) + ";"},
       "AccessExclusiveLock on " + qualified + ", briefly and with no scan",
       "step 2 of 2: the lock is the same LEVEL a plain ADD CONSTRAINT takes, "
       "and that is the point -- what the concurrent build removed is the "
       "index build held under it, not the lock itself",
       /*own=*/true);
  plan.warnings.push_back(
      "there is no NOT VALID form for a unique constraint, so the index build "
      "IS the validation. If (" + quoted_cols + ") on " + qualified +
      " holds duplicates the concurrent build fails and leaves an INVALID "
      "index named \"" + name +
      "\"; USING INDEX then refuses it, so the job stops rather than creating "
      "a constraint nothing checked. Clear it with a drop_index intent before "
      "retrying.");
}

// --- replace_view ----------------------------------------------------------
//
// The counterpart to the S13 rebuild, and deliberately a separate path because
// the two cost wildly different amounts (spike S14, 18.6).
//
// ADD COLUMN is never blocked by a view -- only ALTER COLUMN ... TYPE and DROP
// COLUMN are. But the new column is invisible to every existing view, INCLUDING
// one written as SELECT *: the star is expanded when the view is created and
// the column list is stored, so a later ADD COLUMN never reaches it. "Add it
// and the views pick it up" is false, and false silently.
//
// Exposing it through CREATE OR REPLACE VIEW costs ONE loss rather than eight:
// comment, per-column comments, grants, column-level grants, INSTEAD OF
// triggers, owner and dependent objects all survive. Only reloptions are reset,
// because the WITH clause replaces the list wholesale -- so a view loses
// security_barrier without an error, which is a security property downgraded in
// silence. That one is restored explicitly.
//
// CREATE OR REPLACE can only APPEND columns; reorder, remove, retype and rename
// are all refused. And there is no CREATE OR REPLACE MATERIALIZED VIEW at all,
// so a materialized view falls back to drop-and-recreate under the full
// eight-way restore.
inline void plan_replace_view(const Intent& in, const Observations& obs,
                              Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto schema = in.body.value("schema", "");
  const auto name = in.body.value("name", "");
  const auto qualified = schema + "." + name;
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& v = obs.table(qualified);
  const auto definition = in.body.value("definition", "");
  const auto kind = v.value("kind", "");

  step.txn_class = TxnClass::kRequired;
  step.detail["view"] = qualified;

  if (!v.value("exists", false)) {
    step.sql.push_back("CREATE VIEW " + sql_rel + " AS " + definition + ";");
    if (in.body.contains("comment")) {
      step.sql.push_back("COMMENT ON VIEW " + sql_rel + " IS " +
                         detail::quote_literal(in.body.value("comment", "")) + ";");
    }
    step.lock = "no lock on any existing object";
    step.why = qualified + " does not exist, so this creates it";
    step.detail["method"] = "create";
    return;
  }
  if (kind != "view" && kind != "materialized_view") {
    step.action = Action::kConflict;
    step.why = qualified + " is a " + kind + ", not a view";
    plan.conflicts.push_back(
        qualified + " is a " + kind +
        ". replace_view will not turn a table into a view: that is a data loss "
        "dressed as a definition change.");
    return;
  }

  if (kind == "view") {
    step.sql.push_back("CREATE OR REPLACE VIEW " + sql_rel + " AS " +
                       definition + ";");
    // The one thing CREATE OR REPLACE resets. Re-applied unconditionally when
    // the view had any, because the failure is silent: no error, and a view
    // that was a security barrier quietly stops being one.
    const auto reloptions = v.value("reloptions", json::array());
    if (!reloptions.empty()) {
      std::vector<std::string> o;
      for (const auto& r : reloptions) o.push_back(r.get<std::string>());
      step.sql.push_back("ALTER VIEW " + sql_rel + " SET (" +
                         detail::join(o, ", ") + ");");
      plan.warnings.push_back(
          "CREATE OR REPLACE VIEW resets a view's options, so " + qualified +
          " would silently lose " + detail::join(o, ", ") +
          ". The plan re-applies them in the same transaction; a hand-written "
          "replace would not, and nothing would report it.");
    }
    step.lock = "AccessExclusiveLock on " + qualified + " only, briefly";
    step.why =
        "CREATE OR REPLACE keeps the comment, grants, column grants, INSTEAD "
        "OF triggers, owner and every dependent object -- so this is the cheap "
        "path, and it is available because the definition only appends columns";
    step.detail["method"] = "replace";
    // Said plainly, because the failure arrives as a confusing message about a
    // column name when what the author actually did was reorder a SELECT list.
    plan.warnings.push_back(
        "CREATE OR REPLACE VIEW can only APPEND columns to " + qualified +
        ". Reordering, removing, retyping or renaming an existing column is "
        "refused by PostgreSQL; such a change needs the view dropped and "
        "rebuilt, and every dependent object with it.");
    return;
  }

  // A materialized view has no replace form -- measured, it is a syntax error
  // -- so it falls back to the destructive path and pays the S13 restore.
  step.own_transaction = true;
  step.sql.push_back("DROP MATERIALIZED VIEW " + sql_rel + ";");
  step.sql.push_back("CREATE MATERIALIZED VIEW " + sql_rel + " AS " +
                     definition + ";");
  // The query runs in full while the old view is locked against its readers.
  do_not_rehearse(step, detail::kHeavyNotRehearsed, /*leaves_gap=*/true);
  const auto owner = v.value("owner", "");
  if (!owner.empty()) {
    step.sql.push_back("ALTER MATERIALIZED VIEW " + sql_rel + " OWNER TO " +
                       detail::quote_identifier(owner) + ";");
  }
  step.lock = "AccessExclusiveLock on " + qualified;
  step.why =
      "PostgreSQL has no CREATE OR REPLACE MATERIALIZED VIEW, so this is a "
      "drop and recreate: the query is re-run in full and everything attached "
      "to the old object has to be put back";
  step.detail["method"] = "drop_and_recreate";
  plan.warnings.push_back(
      qualified +
      " is a materialized view, which has no replace form. It is dropped and "
      "recreated WITH DATA, so its query re-runs in full inside the "
      "transaction -- and its indexes, comments and grants go with it. Restate "
      "them in later intents; pg_laswell restores the owner only, because "
      "anything else here would be it inventing objects the spec never named.");
  return;
}

// --- alter_column_type / drop_column ---------------------------------------

namespace detail {

// Splits "character varying(50)" into {"character varying", 50, -1}.
struct TypeShape {
  std::string base;
  long first = -1;   // length, or numeric precision
  long second = -1;  // numeric scale
};

inline TypeShape type_shape(const std::string& t) {
  TypeShape out;
  const auto open = t.find('(');
  if (open == std::string::npos) {
    out.base = t;
    return out;
  }
  out.base = t.substr(0, open);
  while (!out.base.empty() && out.base.back() == ' ') out.base.pop_back();
  const auto close = t.find(')', open);
  const std::string mods =
      t.substr(open + 1, close == std::string::npos ? std::string::npos
                                                    : close - open - 1);
  const auto comma = mods.find(',');
  try {
    out.first = std::stol(mods.substr(0, comma));
    if (comma != std::string::npos) out.second = std::stol(mods.substr(comma + 1));
  } catch (const std::exception&) {
    out.first = -1;  // a type modifier we do not understand is not a claim
  }
  return out;
}

// Whether the change provably avoids rewriting the table.
//
// Only the cases MEASURED on 18.6 return true; everything else is treated as a
// rewrite. The asymmetry is the whole rule: relaxing or dropping a type
// modifier is free, adding or tightening one rewrites, because every existing
// value must be checked against the new limit. So varchar(50) -> varchar(100)
// and varchar(50) -> text are free, and text -> varchar(200) is not -- which is
// the pair that makes a "same family, therefore cheap" shortcut wrong.
//
// Erring towards "rewrite" is deliberate. Reporting a rewrite that does not
// happen costs a cautious plan; reporting none where one occurs is an
// unplanned outage under AccessExclusiveLock.
inline bool provably_no_rewrite(const std::string& from, const std::string& to) {
  const auto a = type_shape(from), b = type_shape(to);
  // Dropping a length limit: varchar(n) -> text.
  if ((a.base == "character varying" || a.base == "character") &&
      b.base == "text") {
    return true;
  }
  if (a.base != b.base) return false;
  if (b.first == -1) return a.first != -1;   // dropping the modifier entirely
  if (a.first == -1) return false;           // adding one: every value checked
  if (a.second != b.second) return false;    // a scale change re-encodes
  return b.first >= a.first;                 // widening only
}

}  // namespace detail

// The change PostgreSQL refuses outright when a view reads the column, so the
// planner's job is the rebuild around it rather than the statement itself.
inline void plan_alter_column_type(const Intent& in, const Observations& obs,
                                   Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto column = in.body.value("column", "");
  const auto target = in.body.value("type", "");

  if (!t.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = qualified + " does not exist";
    plan.conflicts.push_back(step.why);
    return;
  }
  const json columns = t.value("columns", json::object());
  if (!columns.contains(column)) {
    step.action = Action::kConflict;
    step.why = qualified + "." + column + " does not exist";
    plan.conflicts.push_back(
        step.why + ". A type change names a column that must already be there; "
                   "add_column is the intent for one that is not.");
    return;
  }
  const auto current = columns[column].value("type", "");
  if (current == target) {
    step.action = Action::kSatisfied;
    step.why = qualified + "." + column + " is already " + target;
    return;
  }

  const json views = t.value("dependent_views", json::object());
  const auto rebuild = detail::views_to_rebuild(views, column);
  const bool free_change = detail::provably_no_rewrite(current, target);

  step.txn_class = TxnClass::kRequired;
  // Its own transaction, always. The drops, the change and the recreates have
  // to commit together or a reader finds the views missing -- and a plan that
  // let them merge into a neighbouring group would make that window depend on
  // what happened to be next in the spec.
  step.own_transaction = true;

  detail::emit_view_drops(views, rebuild, step);
  step.sql.push_back("ALTER TABLE " + sql_rel + " ALTER COLUMN " +
                     detail::quote_identifier(column) + " TYPE " + target +
                     (in.body.contains("using")
                          ? " USING " + in.body.value("using", "")
                          : "") +
                     ";");
  detail::emit_view_recreates(views, rebuild, step);
  // A rewrite, or at the least every index and dependent materialized view
  // rebuilt, under AccessExclusiveLock.
  do_not_rehearse(step, detail::kHeavyNotRehearsed, /*leaves_gap=*/true);

  step.lock = "AccessExclusiveLock on " + qualified +
              (rebuild.empty() ? "" : " and on every view rebuilt with it");
  if (free_change) {
    step.why = current + " -> " + target +
               " relaxes the type modifier, which PostgreSQL applies without "
               "rewriting the table (measured on 18.6 by relfilenode)";
  } else {
    step.why = current + " -> " + target +
               " is not a provable widening, so assume PostgreSQL rewrites the "
               "whole table: " +
               detail::human_bytes(detail::table_data(obs, qualified, in).bytes) +
               " under AccessExclusiveLock, during which every reader and "
               "writer queues";
    plan.warnings.push_back(
        "alter_column_type on " + qualified + "." + column + " (" + current +
        " -> " + target +
        ") is assumed to rewrite the table. Only a relaxed type modifier is "
        "provably free; this project measures rather than guesses, and the "
        "measured no-rewrite cases are varchar(n)->varchar(m>n), "
        "varchar(n)->text, numeric(p,s)->numeric(p2>=p,s) and a widened "
        "timestamp precision.");
  }
  if (!rebuild.empty()) {
    detail::warn_about_rebuild(views, rebuild, qualified + "." + column, plan);
    step.why += "; " + std::to_string(rebuild.size()) +
                " dependent view(s) block the change and are rebuilt around it";
  }
  step.detail["column"] = column;
  step.detail["from"] = current;
  step.detail["to"] = target;
  step.detail["rewrite"] = free_change ? "no" : "assumed";
  json rebuilt = json::array();
  for (const auto& [level, name] : rebuild) {
    rebuilt.push_back(json{{"view", name}, {"level", level}});
  }
  step.detail["views_rebuilt"] = rebuilt;
}

// Catalog-only in PostgreSQL and therefore fast -- and irreversible, which is
// the part worth saying out loud.
inline void plan_drop_column(const Intent& in, const Observations& obs,
                             Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto column = in.body.value("column", "");

  if (!t.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = qualified + " does not exist";
    plan.conflicts.push_back(step.why);
    return;
  }
  const json columns = t.value("columns", json::object());
  if (!columns.contains(column)) {
    step.action = Action::kSatisfied;
    step.why = "no column " + column + " on " + qualified;
    return;
  }

  const json views = t.value("dependent_views", json::object());
  const auto rebuild = detail::views_to_rebuild(views, column);

  step.txn_class = TxnClass::kRequired;
  step.own_transaction = true;
  detail::emit_view_drops(views, rebuild, step);
  step.sql.push_back("ALTER TABLE " + sql_rel + " DROP COLUMN " +
                     detail::quote_identifier(column) + ";");
  detail::emit_view_recreates(views, rebuild, step);

  step.lock = "AccessExclusiveLock on " + qualified;
  step.why =
      "dropping a column is catalog-only in PostgreSQL -- the data is not "
      "reclaimed, the attribute is marked dropped -- so the statement is fast "
      "whatever the table's size";
  if (!rebuild.empty()) {
    // The views must be rebuilt WITHOUT the column, and their stored
    // definitions still name it. This is the one case the recipe cannot carry.
    step.action = Action::kConflict;
    std::vector<std::string> names;
    for (const auto& [level, name] : rebuild) { (void)level; names.push_back(name); }
    step.why = column + " is read by " + detail::join(names, ", ");
    plan.conflicts.push_back(
        "cannot drop " + qualified + "." + column + ": it is read by " +
        detail::join(names, ", ") +
        ". Unlike a type change, the recorded view definitions cannot be "
        "replayed here -- they still select the column being removed, so "
        "recreating them verbatim would fail. Change or drop those views in "
        "earlier intents, where the new definition is written down and "
        "reviewable. pg_laswell will not guess at a rewritten view body, and "
        "will not emit CASCADE: measured on 18.6, DROP ... CASCADE under a "
        "three-level stack left zero views standing.");
    step.sql.clear();
    return;
  }
  plan.warnings.push_back(
      "dropping " + qualified + "." + column +
      " is irreversible: the values are gone at commit and no revert can "
      "recover them. If they may be needed, capture them in an earlier intent "
      "first.");
  step.detail["column"] = column;
  step.detail["type"] = columns[column].value("type", "");
}

// --- drop_constraint -------------------------------------------------------
//
// The statement is always the same -- there is no concurrent variant and the
// lock is AccessExclusiveLock in every case -- and for a while that argued this
// kind did not belong here at all.
//
// That was wrong, for two reasons. A repository has to be able to express the
// whole change: a constraint dropped OUTSIDE pg_laswell is unsigned, absent
// from the ledger and missing from the dependency graph, so the repository then
// describes a database that does not exist. And there IS a decision, just not
// about which statement to emit -- whether the drop can succeed at all, what
// else it takes with it, and how far the lock reaches.
inline void plan_drop_constraint(const Intent& in, const Observations& obs,
                                 Plan& plan, std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto name = in.body.value("name", "");

  if (!t.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = qualified + " does not exist";
    plan.conflicts.push_back(step.why);
    return;
  }

  const json constraints = t.value("constraints", json::object());
  if (!constraints.contains(name)) {
    step.action = Action::kSatisfied;
    step.why = "no constraint named " + name + " on " + qualified;
    return;
  }
  const auto& c = constraints[name];
  const auto type = c.value("type", "");

  // PostgreSQL refuses to drop a unique constraint a foreign key depends on,
  // and the dependency is visible here through the shared index. Refusing in
  // the planner, naming the dependent, beats failing at execution with a
  // message that suggests CASCADE.
  const auto dependents = c.value("depended_on_by", json::array());
  if (!dependents.empty()) {
    std::vector<std::string> names;
    for (const auto& d : dependents) names.push_back(d.get<std::string>());
    step.action = Action::kConflict;
    step.why = name + " is depended on by " + detail::join(names, ", ");
    plan.conflicts.push_back(
        "\"" + name + "\" on " + qualified + " cannot be dropped: " +
        detail::join(names, ", ") +
        " depends on its index. Drop the dependent constraint first, in an "
        "earlier intent. pg_laswell will not emit CASCADE, because CASCADE "
        "drops objects the spec never named and a signed change must not do "
        "that.");
    return;
  }

  step.txn_class = TxnClass::kRequired;
  step.sql.push_back("ALTER TABLE " + sql_rel + " DROP CONSTRAINT " + detail::quote_identifier(name) + ";");

  // The lock reaches further than the statement reads. Measured on 18.6:
  // dropping a foreign key takes AccessExclusiveLock on the REFERENCED table
  // too -- a stronger lock on the parent than adding the constraint takes, and
  // on a table the statement never names.
  if (type == "f") {
    const auto parent = c.value("references", "");
    step.lock = "AccessExclusiveLock on " + qualified + " AND on " + parent +
                ", which this statement never names";
    step.why = "dropping a foreign key; note the second lock -- it is stronger "
               "on the parent than ADDING the constraint takes, and " + parent +
               " may be the busier table";
  } else {
    step.lock = "AccessExclusiveLock on " + qualified;
    step.why = "dropping a " + std::string(
                   type == "c" ? "check" : type == "u" ? "unique" :
                   type == "x" ? "exclusion" : type == "n" ? "not-null" :
                   type == "p" ? "primary key" : "") +
               " constraint; there is no concurrent variant, so the lock is "
               "brief but exclusive";
  }

  // What goes with it, said before rather than discovered after.
  if (c.value("has_index", false)) {
    plan.warnings.push_back(
        "dropping \"" + name + "\" also drops its index " +
        c.value("index", std::string("(unnamed)")) +
        ", so every lookup that index served becomes a scan. pg_licht "
        "evaluateIndex with hide will say what still plans against it.");
  }
  if (type == "n") {
    plan.warnings.push_back(
        "\"" + name + "\" is a NOT NULL constraint: dropping it makes " +
        qualified + "." + c.value("column", std::string("that column")) +
        " nullable again, which is a change to what the data may contain and "
        "not merely to what is enforced.");
  }
  if (type == "p") {
    plan.warnings.push_back(
        "\"" + name + "\" is the PRIMARY KEY of " + qualified +
        ". Dropping it removes the row identity anything else may rely on, "
        "including a backfill's keyset walk.");
  }

  step.detail["constraint"] = name;
  step.detail["constraint_type"] = type;
}

// --- drop_index ------------------------------------------------------------
//
// A drop is fast whatever else is true -- a catalog change and a file unlink.
// What costs is ACQUIRING the lock: a plain DROP INDEX takes
// AccessExclusiveLock, so it queues behind every reader and everything arriving
// after it queues behind that. So the decision is about contention, not size,
// which is why this rule reads lock_waiters and ignores the table's bytes.
inline void plan_drop_index(const Intent& in, const Observations& obs, Plan& plan,
                            std::vector<Step>& out) {
  Step step;
  step.kind = in.kind_name;
  struct Emit { std::vector<Step>& o; Step& s; ~Emit() { o.push_back(s); } } emit{out, step};

  const auto qualified = in.qualified_table();
  const auto& t = obs.table(qualified);
  const auto name = in.body.value("name", "");

  if (!t.value("exists", false)) {
    step.action = Action::kConflict;
    step.why = qualified + " does not exist";
    plan.conflicts.push_back(step.why);
    return;
  }
  const json indexes = t.value("indexes", json::object());
  if (!indexes.contains(name)) {
    step.action = Action::kSatisfied;
    step.why = "no index named " + name + " on " + qualified;
    return;
  }
  const auto& ex = indexes[name];

  // A constraint's index cannot be dropped on its own; PostgreSQL refuses, and
  // the honest remedy is to drop the constraint.
  if (ex.value("constraint_backed", false)) {
    step.action = Action::kConflict;
    step.why = name + " backs a constraint and cannot be dropped on its own";
    plan.conflicts.push_back(
        "\"" + name + "\" on " + qualified +
        " backs a constraint. PostgreSQL refuses to drop such an index "
        "directly; drop the constraint instead, with a drop_constraint "
        "intent.");
    return;
  }
  if (ex.value("is_unique", false)) {
    plan.warnings.push_back(
        "\"" + name + "\" is UNIQUE. Dropping it removes the uniqueness it "
        "enforces, not merely a lookup path. pg_licht evaluateIndex with hide "
        "will say whether anything still plans against it.");
  }

  const int waiters = t.value("lock_waiters", 0);
  std::string traits_by;
  const auto traits = index_traits(obs, qualified, in, traits_by);
  if (traits.answered && !traits.concurrent) {
    // No concurrent drop here (a hypertable: measured, "DROP INDEX
    // CONCURRENTLY does not support dropping multiple objects"), so a plain
    // one whatever the waiters -- and it locks every part, which is said.
    step.txn_class = TxnClass::kOptional;
    step.lock = "AccessExclusiveLock on " +
                (traits.scope.empty() ? qualified : traits.scope) + ", briefly";
    step.sql.push_back("DROP INDEX " + detail::quote_identifier(in.schema()) + "." +
                       detail::quote_identifier(name) + ";");
    step.why = traits_by + " says a concurrent drop is not possible here -> plain DROP";
    step.detail["index_build_by"] = traits_by;
    if (waiters > 0) {
      plan.warnings.push_back(
          "\"" + name + "\" is dropped plainly although " + std::to_string(waiters) +
          " session(s) already wait on " + qualified + ": a concurrent drop is not "
          "possible there, so this one queues behind them, and everything after it "
          "queues behind it.");
    }
  } else if (waiters == 0) {
    step.txn_class = TxnClass::kOptional;
    step.lock = "AccessExclusiveLock, briefly";
    step.sql.push_back("DROP INDEX " + detail::quote_identifier(in.schema()) + "." + detail::quote_identifier(name) + ";");
    step.why = "0 lock waiters -> plain DROP (transactional, so a failure "
               "leaves nothing behind)";
  } else {
    step.txn_class = TxnClass::kForbidden;
    step.lock = "ShareUpdateExclusiveLock";
    step.sql.push_back("DROP INDEX CONCURRENTLY " + detail::quote_identifier(in.schema()) + "." + detail::quote_identifier(name) + ";");
    step.why = std::to_string(waiters) +
               " lock waiters already on " + qualified +
               " -> concurrent drop; a plain DROP would queue behind them and "
               "everything arriving after it would queue behind that";
  }
  step.detail["index"] = name;
  step.detail["schema"] = in.schema();
}

// --- set_not_null ----------------------------------------------------------
//
// A bare SET NOT NULL takes AccessExclusiveLock AND scans the whole table --
// measured -- so the table is unavailable for the length of the scan.
//
// The safe form uses a CHECK constraint to do the scanning under a weaker lock:
//
//   1. ADD CONSTRAINT ... CHECK (col IS NOT NULL) NOT VALID
//      AccessExclusiveLock (measured on 18.6; only a foreign key gets the
//      weaker ShareRowExclusiveLock), no scan, brief.
//   2. VALIDATE CONSTRAINT
//      ShareUpdateExclusiveLock -- does NOT block reads or writes -- and this
//      is where the scan happens.
//   3. SET NOT NULL
//      still AccessExclusiveLock, but PostgreSQL skips the scan because the
//      validated CHECK already proves it: 24ms on 5000 rows, measured.
//   4. DROP the CHECK, which is now redundant and costs time on every insert.
//
// Each of the first three MUST be in its own transaction. If 1 and 2 shared
// one, the AccessExclusiveLock from 1 would be held across 2's scan and the
// recipe would buy nothing at all.
inline void plan_set_not_null(const Intent& in, const Observations& obs, Plan& plan,
                              std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto column = in.body.value("column", "");
  // Deliberately NOT <table>_<column>_not_null.
  //
  // PostgreSQL 18+ records NOT NULL constraints in pg_constraint and names
  // them exactly that. Measured on 18.6: a temporary CHECK squatting on that
  // name forces the permanent constraint to become t_v_not_null1, leaving the
  // database with an auto-suffixed name for good, as a side effect of how the
  // column was set rather than of anything anyone asked for. The scan is
  // skipped on the strength of the constraint's EXPRESSION, never its name, so
  // a distinct name costs nothing.
  const auto check = in.table() + "_" + column + "_laswell_nn";

  auto fail = [&](const std::string& why, const std::string& detail) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(detail);
    out.push_back(std::move(s));
  };

  if (!t.value("exists", false)) {
    fail(qualified + " does not exist", qualified + " does not exist");
    return;
  }
  const json columns = t.value("columns", json::object());
  if (!columns.contains(column)) {
    fail(qualified + "." + column + " does not exist",
         qualified + "." + column + " does not exist, so it cannot be set NOT NULL");
    return;
  }
  if (columns[column].value("not_null", false)) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kSatisfied;
    s.why = qualified + "." + column + " is already NOT NULL";
    out.push_back(std::move(s));
    return;
  }

  auto make = [&](TxnClass c, const std::string& sql, const std::string& lock,
                  const std::string& why, bool own) {
    Step s;
    s.kind = in.kind_name;
    s.txn_class = c;
    s.own_transaction = own;
    s.lock = lock;
    s.why = why;
    s.sql.push_back(sql);
    s.detail["column"] = column;
    s.detail["qualified"] = qualified;
    // Every step of this recipe but the VALIDATE asks for an exclusive lock.
    if (sql.find("VALIDATE CONSTRAINT") == std::string::npos) weaker_lock_first(s, {sql_rel});
    out.push_back(std::move(s));
  };

  // The four steps below lean on VALIDATE CONSTRAINT to do the scan under a
  // weak lock. Where that is refused, the scan can only happen inside SET NOT
  // NULL itself, under its AccessExclusiveLock, and no check is added at all.
  std::string traits_by;
  const auto traits = constraint_traits(obs, qualified, traits_by);
  if (traits.answered && !traits.separate_validation) {
    Step one;
    one.kind = in.kind_name;
    one.sql.push_back("ALTER TABLE " + sql_rel + " ALTER COLUMN " +
                      detail::quote_identifier(column) + " SET NOT NULL;");
    validate_in_one_step(one, plan, traits, traits_by, qualified,
                         "NOT NULL on column \"" + column + "\"", "AccessExclusiveLock",
                         "Reads and writes on");
    one.detail["column"] = column;
    one.detail["qualified"] = qualified;
    out.push_back(std::move(one));
    return;
  }

  // Resumed where an earlier attempt stopped. Its check may be there already:
  // NOT VALID when the VALIDATE failed on a null -- which the dry run no
  // longer looks for -- or valid when it stopped after that.
  const auto have = detail::constraint_state(t, check);

  if (have == detail::ConstraintState::kAbsent) {
    make(TxnClass::kRequired,
         "ALTER TABLE " + sql_rel + " ADD CONSTRAINT " +
             detail::quote_identifier(check) + " CHECK (" +
             detail::quote_identifier(column) + " IS NOT NULL) NOT VALID;",
         "AccessExclusiveLock, briefly: reads and writes wait while it is "
         "requested and held; NOT VALID means no scan",
         "step 1 of 4: a NOT VALID check costs no scan, so the exclusive lock is "
         "held only for the catalog change. It still has to be GRANTED: behind a "
         "long transaction or an autovacuum on the table it waits, and every "
         "reader and writer queues behind it until lock_timeout",
         /*own=*/true);
  }

  if (have != detail::ConstraintState::kValid) {
    make(TxnClass::kRequired,
         "ALTER TABLE " + sql_rel + " VALIDATE CONSTRAINT " + detail::quote_identifier(check) + ";",
         "ShareUpdateExclusiveLock -- does NOT block reads or writes",
         "step 2 of 4: this is where the scan happens, and it happens under a "
         "lock that lets the application keep working. It must be its own "
         "transaction, or step 1's stronger lock would be held across it",
         /*own=*/true);
    do_not_rehearse(out.back(), detail::kScanNotRehearsed, /*leaves_gap=*/false);
  }

  make(TxnClass::kRequired,
       "ALTER TABLE " + sql_rel + " ALTER COLUMN " + detail::quote_identifier(column) + " SET NOT NULL;",
       "AccessExclusiveLock, but no scan",
       "step 3 of 4: still an exclusive lock, but PostgreSQL skips the scan "
       "because the validated CHECK already proves the column has no nulls "
       "(measured: 24ms on 5000 rows)",
       /*own=*/true);
  // Unless the check is valid ALREADY, the dry run has not validated it, and
  // SET NOT NULL there would scan the table under AccessExclusiveLock.
  if (have != detail::ConstraintState::kValid) {
    do_not_rehearse(out.back(), detail::kNeedsTheScan, /*leaves_gap=*/true);
  }

  if (!in.body.value("keep_check", false)) {
    make(TxnClass::kRequired,
         "ALTER TABLE " + sql_rel + " DROP CONSTRAINT " + detail::quote_identifier(check) + ";",
         "AccessExclusiveLock, briefly",
         "step 4 of 4: the CHECK is redundant once the column is NOT NULL, and "
         "a redundant constraint costs time on every insert. Set keep_check to "
         "keep it",
         /*own=*/true);
  }
}

// --- add_foreign_key -------------------------------------------------------
//
// Measured on 18.6: adding a foreign key takes ShareRowExclusiveLock on the
// child AND on the parent -- NOT VALID or not -- and a validating add HOLDS
// THEM FOR THE WHOLE SCAN, so writes to both tables are blocked for its
// duration. (This said RowShareLock on the parent until pg_locks was read for
// the NOT VALID form; RowShareLock is what VALIDATE takes there.) The two-step
// form takes the same strong lock for a catalog change only, then does the scan
// under ShareUpdateExclusiveLock, which does not block writes.
//
// The parent's lock is the one people are surprised by: a statement that names
// one table routinely locks two, and the table nobody mentioned is often the
// busier one.
inline void plan_add_foreign_key(const Intent& in, const Observations& obs,
                                 Plan& plan, std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto sql_rel = detail::quote_qualified(qualified);
  const auto& t = obs.table(qualified);
  const auto name = in.body.value("name", "");
  const auto parent = in.body.value("references_schema", "") + "." +
                      in.body.value("references_table", "");

  if (!t.value("exists", false)) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = qualified + " does not exist";
    plan.conflicts.push_back(s.why);
    out.push_back(std::move(s));
    return;
  }

  std::vector<std::string> cols, refs;
  for (const auto& c : in.body.value("columns", json::array())) {
    cols.push_back(c.get<std::string>());
  }
  for (const auto& c : in.body.value("references_columns", json::array())) {
    refs.push_back(c.get<std::string>());
  }

  // Index the FK column, or every parent update and delete scans the child.
  bool supported = false;
  const json indexes = t.value("indexes", json::object());
  for (auto it = indexes.begin(); it != indexes.end(); ++it) {
    if (it.value().value("leading_column", "") == (cols.empty() ? "" : cols[0])) {
      supported = true;
    }
  }
  if (!supported && !cols.empty()) {
    plan.warnings.push_back(
        "no index leads with " + qualified + "." + cols[0] +
        ", so every UPDATE or DELETE on " + parent +
        " will scan " + qualified +
        " to check this constraint. Add the index first, in an earlier intent.");
  }

  // Quoted, every name: a table called "order" or a column called "end" is a
  // reserved word, and unquoted this statement was a syntax error for it.
  std::vector<std::string> quoted_cols, quoted_refs;
  for (const auto& c : cols) quoted_cols.push_back(detail::quote_identifier(c));
  for (const auto& c : refs) quoted_refs.push_back(detail::quote_identifier(c));
  // PERIOD before the last column of each list: the foreign key that
  // references a key WITHOUT OVERLAPS. Measured on 18.6: NOT VALID and
  // VALIDATE take the locks an ordinary foreign key's do, so the recipe below
  // is unchanged.
  if (in.body.value("period", false) && !quoted_cols.empty()) {
    quoted_cols.back() = "PERIOD " + quoted_cols.back();
    quoted_refs.back() = "PERIOD " + quoted_refs.back();
  }
  std::string clause =
      "FOREIGN KEY (" + detail::join(quoted_cols, ", ") + ") REFERENCES " +
      detail::quote_qualified(parent) + " (" + detail::join(quoted_refs, ", ") + ")";
  if (in.body.contains("on_delete")) {
    clause += " ON DELETE " + in.body.value("on_delete", "");
  }
  if (in.body.contains("on_update")) {
    clause += " ON UPDATE " + in.body.value("on_update", "");
  }

  std::string traits_by;
  const auto traits = constraint_traits(obs, qualified, traits_by);
  if (traits.answered && !traits.separate_validation) {
    Step one;
    one.kind = in.kind_name;
    one.sql.push_back("ALTER TABLE " + sql_rel + " ADD CONSTRAINT " +
                      detail::quote_identifier(name) + " " + clause + ";");
    validate_in_one_step(one, plan, traits, traits_by, qualified,
                         "foreign key \"" + name + "\"", "ShareRowExclusiveLock",
                         "Writes to " + parent + " and to");
    one.lock += "; ShareRowExclusiveLock on " + parent + " for as long";
    one.detail["constraint"] = name;
    one.detail["references"] = parent;
    out.push_back(std::move(one));
    return;
  }

  // As for a check: an earlier attempt may have left it NOT VALID.
  const auto have = detail::constraint_state(t, name);
  if (have == detail::ConstraintState::kValid) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kSatisfied;
    s.why = "constraint " + name + " already exists on " + qualified + " and is valid";
    out.push_back(std::move(s));
    return;
  }

  Step add;
  add.kind = in.kind_name;
  add.txn_class = TxnClass::kRequired;
  add.own_transaction = true;
  add.lock = "ShareRowExclusiveLock on " + qualified + " and on " + parent +
             ", briefly: writes to both wait, reads do not; NOT VALID means no scan";
  add.sql.push_back("ALTER TABLE " + sql_rel + " ADD CONSTRAINT " + detail::quote_identifier(name) + " " +
                    clause + " NOT VALID;");
  add.why =
      "step 1 of 2: NOT VALID takes the same strong locks as a validating add "
      "but for a catalog change only, so they are held for milliseconds rather "
      "than for the length of a scan. Note the second lock: this statement "
      "names one table and locks two, and " + parent +
      " may be the busier one";
  add.detail["constraint"] = name;
  add.detail["references"] = parent;
  // ShareRowExclusiveLock conflicts with autovacuum too, and on BOTH tables.
  weaker_lock_first(add, {sql_rel, detail::quote_qualified(parent)});
  const bool resuming = have == detail::ConstraintState::kNotValid;
  if (!resuming) out.push_back(std::move(add));

  Step validate;
  validate.kind = in.kind_name;
  validate.txn_class = TxnClass::kRequired;
  validate.own_transaction = true;
  validate.lock = "ShareUpdateExclusiveLock on " + qualified + " and RowShareLock on " +
                  parent + " -- neither blocks reads or writes";
  validate.sql.push_back("ALTER TABLE " + sql_rel + " VALIDATE CONSTRAINT " + detail::quote_identifier(name) + ";");
  validate.why = resuming
      ? "the constraint is already there, NOT VALID: an earlier attempt added it "
        "and did not finish validating. This resumes at the scan, under a lock "
        "that lets the application keep working"
      : "step 2 of 2: the scan, under a lock that lets the application keep "
        "working. It must be its own transaction, or step 1's "
        "ShareRowExclusiveLock would be held across it and the two-step form "
        "would buy nothing";
  validate.detail["constraint"] = name;
  do_not_rehearse(validate, detail::kScanNotRehearsed, /*leaves_gap=*/false);
  out.push_back(std::move(validate));
}

// An exclusion constraint. What is there is compared by name and type, as for
// a unique constraint; what is to be built goes the one way there is.
inline void plan_add_exclusion_constraint(const Intent& in, const Observations& obs,
                                          Plan& plan, std::vector<Step>& out) {
  const auto qualified = in.qualified_table();
  const auto& t = obs.table(qualified);
  const auto name = in.body.value("name", "");
  auto fail = [&](const std::string& why, const std::string& said) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(said);
    out.push_back(std::move(s));
  };
  if (!t.value("exists", false)) {
    fail(qualified + " does not exist", qualified + " does not exist");
    return;
  }
  const json cols = t.value("columns", json::object());
  const auto method = in.body.value("using", std::string("gist"));
  detail::LockedBuild c;
  c.name = name;
  c.what = "exclusion constraint";
  c.gist = method == "gist";
  std::vector<std::string> elements;
  for (const auto& e : in.body.value("elements", json::array())) {
    const auto op = e.value("with", "");
    if (e.contains("column")) {
      const auto col = e.value("column", "");
      if (!cols.contains(col)) {
        fail(qualified + "." + col + " does not exist",
             qualified + "." + col + " does not exist, so no constraint can compare it");
        return;
      }
      c.index_columns.push_back(col);
      if (op == "=") c.equal_columns.push_back(col);
      elements.push_back(detail::quote_identifier(col) + " WITH " + op);
    } else {
      elements.push_back("(" + e.value("expression", "") + ") WITH " + op);
    }
  }
  c.clause = "EXCLUDE USING " + detail::quote_identifier(method) + " (" +
             detail::join(elements, ", ") + ")";
  if (in.body.contains("where")) c.clause += " WHERE (" + in.body.value("where", "") + ")";

  const json constraints = t.value("constraints", json::object());
  const bool unfinished =
      t.value("kind", "") == "partitioned_table" && constraints.contains(name) &&
      constraints[name].value("type", "") == "x" &&
      !t.value("indexes", json::object()).value(name, json::object()).value("is_valid", true);
  if (constraints.contains(name) && !unfinished) {
    const auto type = constraints[name].value("type", "");
    if (type == "x") {
      Step s;
      s.kind = in.kind_name;
      s.action = Action::kSatisfied;
      s.why = name + " is already present on " + qualified;
      out.push_back(std::move(s));
      return;
    }
    fail(name + " exists as a different constraint type",
         name + " already exists on " + qualified + " as contype '" + type +
             "', not as an exclusion constraint. Drop it in an earlier intent if it is "
             "to be replaced.");
    return;
  }
  plan_locked_build(in, obs, t, c, plan, out);
}

// set_text_search_mapping: the mapping stated, the statement chosen, and the
// indexes that were built with the old mapping rebuilt.
inline void plan_set_text_search_mapping(const Intent& in, const Observations& obs,
                                         Plan& plan, std::vector<Step>& out) {
  const auto schema = in.body.value("schema", "");
  const auto name = in.body.value("name", "");
  const auto config = schema + "." + name;
  const auto sql_config = detail::quote_identifier(schema) + "." + detail::quote_identifier(name);
  const auto& o = obs.object(object_key_for(in));
  auto fail = [&](const std::string& why, const std::string& said) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kConflict;
    s.why = why;
    plan.conflicts.push_back(said);
    out.push_back(std::move(s));
  };
  if (!o.value("exists", false)) {
    fail("text search configuration " + config + " does not exist",
         "text search configuration " + config + " does not exist. create_object with "
         "object_type TEXT SEARCH CONFIGURATION is the intent that creates one; this "
         "kind changes the mapping of one that is there.");
    return;
  }

  const auto quoted_name = [](const std::string& given) {
    return given.find('.') == std::string::npos ? detail::quote_identifier(given)
                                                : detail::quote_qualified(given);
  };
  std::vector<std::string> token_list;
  for (const auto& tk : in.body.value("tokens", json::array())) {
    token_list.push_back(tk.get<std::string>());
  }

  // A configuration an earlier intent of this specification creates is not in
  // the catalog to compare with, so the statements are the pair that is right
  // whatever it holds -- measured on 18.6: DROP MAPPING IF EXISTS passes over
  // a token type with no mapping, and ADD MAPPING then never meets one that is
  // there. What the catalog would have refused beforehand -- an unknown token
  // type, a dictionary that is not there -- the dry run refuses instead, by
  // running both statements after the one that creates the configuration.
  if (o.value("created_in_spec", false)) {
    std::vector<std::string> dicts;
    for (const auto& d : in.body.value("dictionaries", json::array())) {
      dicts.push_back(quoted_name(d.get<std::string>()));
    }
    Step step;
    step.kind = in.kind_name;
    step.txn_class = TxnClass::kRequired;
    step.sql.push_back("ALTER TEXT SEARCH CONFIGURATION " + sql_config +
                       " DROP MAPPING IF EXISTS FOR " + detail::join(token_list, ", ") + ";");
    if (!dicts.empty()) {
      step.sql.push_back("ALTER TEXT SEARCH CONFIGURATION " + sql_config + " ADD MAPPING FOR " +
                         detail::join(token_list, ", ") + " WITH " + detail::join(dicts, ", ") +
                         ";");
    }
    step.lock = "none on any table: the configuration's catalog rows only";
    step.why = config + " is created earlier in this specification, so its mapping is "
               "set without comparing with a catalog that does not hold it yet: whatever "
               "it copied for these token types is dropped and the mapping added";
    step.detail["configuration"] = config;
    out.push_back(std::move(step));
    plan.warnings.push_back(
        "the mapping of " + config + " is planned without the catalog, because the "
        "configuration is created by an earlier intent of this specification: its token "
        "types and dictionaries are checked by the dry run, not before it, and a "
        "dictionary named without a schema is found by the search path of the "
        "connection that runs the job. Set the mapping before any index is built with "
        "the configuration: one built in between would hold vectors of the copied "
        "mapping.");
    return;
  }

  // A dictionary that is not in the catalog may be one an extension brings,
  // where an earlier intent of this specification creates the extension.
  bool extension_created_here = false;
  for (const auto& [key, value] : obs.objects.items()) {
    if (key.rfind("extension:", 0) == 0 && value.value("created_in_spec", false)) {
      extension_created_here = true;
    }
  }

  // Each dictionary resolved to schema.name, so that the statement does not
  // depend on the search_path of whichever connection runs it.
  std::vector<std::string> want;
  std::vector<std::string> quoted_want;
  bool unresolved = false;
  for (const auto& d : in.body.value("dictionaries", json::array())) {
    const auto given = d.get<std::string>();
    std::string found;
    int candidates = 0;
    for (const auto& known : o.value("dictionaries", json::array())) {
      const auto full = known.value("schema", "") + "." + known.value("name", "");
      if (given.find('.') != std::string::npos) {
        if (full == given) { found = full; candidates = 1; break; }
      } else if (known.value("name", "") == given && known.value("visible", false)) {
        found = full;
        ++candidates;
      }
    }
    if (candidates != 1 && extension_created_here) {
      // Written as given, and left to the dry run, which has created the
      // extension by the time it reaches this step.
      unresolved = true;
      want.push_back(given);
      quoted_want.push_back(quoted_name(given));
      continue;
    }
    if (candidates != 1) {
      fail("text search dictionary " + given + " was not found",
           "set_text_search_mapping on " + config + ": no text search dictionary \"" + given +
               "\" " + (given.find('.') == std::string::npos
                            ? "is on the search path of this connection"
                            : "exists") +
               ". A dictionary an extension supplies is there once the extension is -- "
               "unaccent's comes with create_extension unaccent -- and one in a schema "
               "off the search path is named as schema.name.");
      return;
    }
    want.push_back(found);
    quoted_want.push_back(detail::quote_qualified(found));
  }
  if (unresolved) {
    plan.warnings.push_back(
        "a dictionary of the mapping of " + config + " is not in the catalog, and an "
        "earlier intent of this specification creates an extension that may bring it: "
        "it is written as given and checked by the dry run, not before it.");
  }

  const json known_tokens = o.value("tokens", json::array());
  const json mapping = o.value("mapping", json::object());
  std::vector<std::string> add, alter, drop;
  for (const auto& tk : in.body.value("tokens", json::array())) {
    const auto token = tk.get<std::string>();
    if (std::find(known_tokens.begin(), known_tokens.end(), token) == known_tokens.end()) {
      fail(token + " is not a token type of " + config,
           "set_text_search_mapping on " + config + ": its parser has no token type \"" +
               token + "\". PostgreSQL: \"token type ... does not exist\". The default "
               "parser's are listed by ts_token_type('default').");
      return;
    }
    std::vector<std::string> have;
    for (const auto& d : mapping.value(token, json::array())) have.push_back(d.get<std::string>());
    if (have == want) continue;
    if (want.empty()) drop.push_back(token);
    else if (have.empty()) add.push_back(token);
    else alter.push_back(token);
  }
  if (add.empty() && alter.empty() && drop.empty()) {
    Step s;
    s.kind = in.kind_name;
    s.action = Action::kSatisfied;
    s.why = config + " already maps " +
            detail::join([&] { std::vector<std::string> v;
                               for (const auto& tk : in.body["tokens"]) v.push_back(tk.get<std::string>());
                               return v; }(), ", ") +
            (want.empty() ? " to nothing" : " to " + detail::join(want, ", "));
    out.push_back(std::move(s));
    return;
  }

  Step step;
  step.kind = in.kind_name;
  step.txn_class = TxnClass::kRequired;
  step.own_transaction = true;
  const std::string head = "ALTER TEXT SEARCH CONFIGURATION " + sql_config;
  if (!add.empty()) {
    step.sql.push_back(head + " ADD MAPPING FOR " + detail::join(add, ", ") + " WITH " +
                       detail::join(quoted_want, ", ") + ";");
  }
  if (!alter.empty()) {
    step.sql.push_back(head + " ALTER MAPPING FOR " + detail::join(alter, ", ") + " WITH " +
                       detail::join(quoted_want, ", ") + ";");
  }
  if (!drop.empty()) {
    step.sql.push_back(head + " DROP MAPPING FOR " + detail::join(drop, ", ") + ";");
  }
  // Measured on 18.6: no relation is locked, only the configuration's own
  // catalog rows are written.
  step.lock = "none on any table: the configuration's catalog rows only";
  step.why = "a catalog change, and it takes effect for every to_tsvector and to_tsquery "
             "that names " + config + " from its commit on -- while whatever was computed "
             "before it keeps the old result";
  step.detail["configuration"] = config;
  out.push_back(std::move(step));

  // What was built with the old mapping. Measured on 18.6: a row indexed before
  // the change was found by neither the old spelling nor the new one until its
  // index was rebuilt -- the query is parsed with the new mapping and the index
  // still holds the old vectors.
  std::size_t rebuilt = 0;
  std::vector<std::string> not_rebuilt;
  for (const auto& ix : o.value("indexes", json::array())) {
    const auto table = ix.value("table", "");
    const auto ischema = ix.value("schema", "");
    const auto iname = ix.value("index", "");
    std::string by;
    const auto traits = index_traits(obs, table, in, by);
    // Where a module says the rows are in parts and an index over the whole
    // cannot be built concurrently, it cannot be rebuilt as a whole either
    // (TimescaleDB: "reindexing of a specific index on a hypertable is
    // unsupported"). Each part's index depends on the configuration itself and
    // is in this list on its own.
    if (traits.answered && !traits.concurrent) {
      not_rebuilt.push_back(ischema + "." + iname + " (" + by + ": rebuilt through the "
                            "indexes of its parts, which follow)");
      continue;
    }
    ++rebuilt;
    Step r;
    r.kind = in.kind_name;
    r.txn_class = TxnClass::kForbidden;
    r.sql = {"REINDEX INDEX CONCURRENTLY " + detail::quote_identifier(ischema) + "." +
             detail::quote_identifier(iname) + ";"};
    r.lock = "ShareUpdateExclusiveLock on " + table + " -- reads and writes continue";
    r.why = ischema + "." + iname + " was built with " + config +
            " as it was (" + detail::human_bytes(ix.value("bytes", 0LL)) +
            "), and answers from the old vectors until it is rebuilt";
    r.detail["index"] = iname;
    r.detail["schema"] = ischema;
    r.detail["configuration"] = config;
    out.push_back(std::move(r));

    Step verify;
    verify.kind = "verify_index_valid";
    verify.txn_class = TxnClass::kOptional;
    verify.lock = "none (catalog read)";
    verify.why = "a REINDEX CONCURRENTLY that fails leaves the old index in place and "
                 "an INVALID copy beside it; this is what says the rebuild finished";
    verify.detail = json{{"schema", ischema}, {"index", iname}};
    out.push_back(std::move(verify));
  }
  if (rebuilt > 0 || !not_rebuilt.empty()) {
    plan.warnings.push_back(
        "changing the mapping of " + config + " leaves " + std::to_string(rebuilt) +
        " index(es) built with it holding the old vectors, and a search through one can "
        "miss rows until it is rebuilt. The plan rebuilds each with REINDEX INDEX "
        "CONCURRENTLY right after the change; between the change and the end of an "
        "index's rebuild its answers are not to be trusted. If a rebuild fails the "
        "mapping stays changed and a later plan finds nothing left to do, so that index "
        "has then to be rebuilt by hand." +
        (not_rebuilt.empty() ? "" : " Not rebuilt as a whole: " +
                                        detail::join(not_rebuilt, "; ") + "."));
  }
  const json others = o.value("other_dependents", json::array());
  std::vector<std::string> named;
  for (const auto& d : others) named.push_back(d.get<std::string>());
  plan.warnings.push_back(
      "a tsvector that is STORED was computed with the old mapping of " + config +
      " and is not recomputed by anything here: a generated column, a column a trigger "
      "fills, a materialized view. " +
      (named.empty() ? "The catalog records none that names the configuration, which "
                       "does not cover one filled by a trigger or by the application."
                     : "The catalog records these as depending on it: " +
                           detail::join(named, "; ") + "."));
}

// --- the planner ----------------------------------------------------------

namespace detail {
// The COMMENT ON a creating kind's optional `comment` becomes, appended to the
// step that leaves the object in place: the LAST step the plan applies. For a
// foreign key or a check that is the VALIDATE after the NOT VALID add, for a
// unique constraint the ADD ... USING INDEX after the concurrent build, and
// for the rest the one statement that creates it -- in every case the object
// exists by then, and the comment commits with it.
//
// Nothing is appended when no step applies: an object that already exists is
// reported satisfied without comparing its comment, as create_table does, and
// set_comment is the kind that changes one.
//
// Measured on 18.6: each COMMENT ON below succeeds in the transaction that
// created the object. A comment on a constraint, trigger, policy or rule takes
// AccessShareLock on its table and ShareUpdateExclusiveLock on the object; on
// an extension, publication or subscription, ShareUpdateExclusiveLock on the
// object only. Both are weaker than what creating the object already holds.
inline void append_creation_comment(const Intent& in, std::vector<Step>& steps) {
  if (!in.body.contains("comment")) return;
  const auto name = quote_identifier(in.body.value("name", ""));
  const auto on_table = [&] { return " ON " + quote_qualified(in.qualified_table()); };
  std::string target;
  switch (in.kind) {
    case IntentKind::kAddForeignKey:
    case IntentKind::kAddCheckConstraint:
    case IntentKind::kAddUniqueConstraint:
    case IntentKind::kAddPrimaryKey:
    case IntentKind::kAddExclusionConstraint:
      target = "CONSTRAINT " + name + on_table();
      break;
    case IntentKind::kCreateTrigger: target = "TRIGGER " + name + on_table(); break;
    case IntentKind::kCreatePolicy:  target = "POLICY " + name + on_table(); break;
    case IntentKind::kCreateRule:    target = "RULE " + name + on_table(); break;
    case IntentKind::kCreateExtension:    target = "EXTENSION " + name; break;
    case IntentKind::kCreatePublication:  target = "PUBLICATION " + name; break;
    case IntentKind::kCreateSubscription: target = "SUBSCRIPTION " + name; break;
    default: return;  // kinds that document themselves, or create nothing named
  }
  for (auto it = steps.rbegin(); it != steps.rend(); ++it) {
    if (it->action != Action::kApply || it->sql.empty()) continue;
    it->sql.push_back("COMMENT ON " + target + " IS " +
                      quote_literal(in.body.value("comment", "")) + ";");
    return;
  }
}
}  // namespace detail

inline Plan plan_migration(const Spec& spec, const Observations& obs,
                           const ExecutorConfig& cfg) {
  Plan plan;
  plan.spec_id = spec.id;
  plan.spec_digest = spec.digest;
  plan.budget = detail::compute_budget(obs, cfg);
  const int maintenance_mb = plan.budget.contains("maintenanceWorkMem")
                                 ? plan.budget["maintenanceWorkMem"].value("perStepMb", 0)
                                 : 0;

  if (spec.min_server_version > 0 && obs.server_version > 0 &&
      obs.server_version < spec.min_server_version) {
    plan.ok = false;
    plan.conflicts.push_back(
        "the spec requires server version " + std::to_string(spec.min_server_version) +
        " and this server is " + std::to_string(obs.server_version));
    return plan;
  }
  if (obs.server.value("is_in_recovery", false)) {
    plan.ok = false;
    plan.conflicts.push_back(
        "this connection is a standby (pg_is_in_recovery() is true); "
        "pg_laswell will not apply a migration to a replica");
    return plan;
  }

  // A module's plan-level guard: a condition of the TOPOLOGY rather than of any
  // one intent, and therefore one no per-kind planner can own. It runs before
  // any step is planned and may refuse the whole plan, the same shape as the
  // standby check above.
  //
  // Beside that check deliberately: both say "this database is not one a
  // migration should be applied to right now", and both are cheaper to answer
  // than anything downstream.
  // REFUSAL-ONLY BY CONSTRUCTION, not by asking nicely. The first version was a
  // raw block with `plan` in lexical scope, and an audit proved what that
  // permits: a guard pushing a warning compiled clean, so a guard could have
  // fabricated a step. That is the forbidden shape -- a module altering what
  // core emits -- available by accident.
  //
  // A module now provides a FUNCTION, and core calls it with (spec, obs), the
  // budget read-only, and two callbacks: refuse, and advise. `plan` is not
  // passed, so a guard cannot reach it: it can say no and say why, or add an
  // advisory -- a sentence outside planDigest that changes no statement.
  {
    std::vector<std::string> refusals;
    // maybe_unused because a PostgreSQL-only build has no guard to call it, and
    // -Werror=unused-but-set-variable is not wrong to notice that.
    [[maybe_unused]] const auto refuse = [&refusals](std::string why) {
      refusals.push_back(std::move(why));
    };
    // The one other thing a guard may do: add an ADVISORY, a sentence that is
    // shown and never hashed and never changes a statement. Same shape as
    // refuse, and the same reason for it -- a callback that appends a string
    // cannot reach the plan.
    [[maybe_unused]] const auto advise = [&plan](std::string note) {
      plan.advisories.push_back(std::move(note));
    };
    // The budget is passed read-only so a guard can say what maintenance_work_mem
    // a step will run with, which core decides there; it is outside planDigest.
    [[maybe_unused]] const json& budget = plan.budget;
#define PGLASWELL_PLAN_GUARD(guard_fn) guard_fn(spec, obs, budget, refuse, advise);
#include "modules/enabled_guards.h"
#undef PGLASWELL_PLAN_GUARD
    // A module whose reading could not be taken. Its slot is absent, and to a
    // module absent means "not installed": planned on, a hypertable would be
    // treated as a plain table and a distributed one as local. So nothing is
    // planned, and the refusal carries the server's own message.
    for (const auto& [module, error] : obs.extension_errors.items()) {
      refusals.push_back(
          "the " + module + " module could not read this database, so nothing is "
          "planned: without that reading a table the extension manages would be "
          "planned as an ordinary one. The server said: " +
          (error.is_string() ? error.get<std::string>() : error.dump()) +
          ". This is about the role or the extension's state, not about the "
          "specification -- a role lacking USAGE on one of the extension's schemas, "
          "or an extension release older than the module supports, are the usual "
          "causes.");
    }
    if (!refusals.empty()) {
      plan.ok = false;
      for (auto& r : refusals) plan.conflicts.push_back(std::move(r));
      return plan;
    }
  }

  int ordinal = 0;
  int group = 1;
  TxnClass previous = TxnClass::kRequired;
  bool first = true;

  // Each intent is planned against the catalog as its predecessors will leave
  // it, not as it is now. See project() above.
  Observations projected = obs;

  // A table we could not read is a table we must not plan against. This is not
  // a degraded reading to work around: observation is bounded by lock_timeout
  // precisely so that "something holds a strong lock on your target right now"
  // arrives as a fact rather than as a hang, and planning a migration on top of
  // an in-flight ALTER TABLE is the thing that must not happen.
  for (const auto& in : spec.intents) {
    const auto& t = projected.table(in.qualified_table());
    if (t.value("observation_blocked", false)) {
      plan.ok = false;
      plan.conflicts.push_back(t.value("blocked_reason", "observation blocked"));
      return plan;
    }
  }

  // An add_column planned as part of an earlier one's recipe: its ordinal, and
  // the ordinal of the intent that leads the group.
  std::map<std::size_t, std::size_t> planned_with;
  for (const auto& in : spec.intents) {
    // An intent may need more than one step, and more importantly more than
    // one TRANSACTION. The safe way to add a foreign key is ADD ... NOT VALID
    // and then VALIDATE, and it only works if the first COMMITS before the
    // second runs -- otherwise the ShareRowExclusiveLock is held across the
    // scan anyway and the two-step recipe buys nothing.
    std::vector<Step> emitted;
    switch (in.kind) {
// Vendor module kinds. One uniform signature, so the generated arm is the same
// shape for every module -- and the enum being closed means -Wswitch still
// fails the build if a module adds a kind and forgets its planner.
#define PGLASWELL_KIND(spec_name, enum_id, parse_fn, plan_fn) \
      case IntentKind::enum_id: plan_fn(in, projected, cfg, plan, emitted); break;
#include "modules/enabled_kinds.inc"
#undef PGLASWELL_KIND
      case IntentKind::kAddColumn: {
        // Consecutive NOT NULL columns with "fill" on one table are ONE
        // recipe (filled_column_group): planned at the first of them, and the
        // others say so instead of walking the table again.
        const auto led = planned_with.find(in.ordinal);
        if (led != planned_with.end()) {
          Step s;
          s.kind = in.kind_name;
          s.action = Action::kSatisfied;
          s.why = "planned together with intent " + std::to_string(led->second) +
                  ": " + in.body.value("column", "") + " is added and filled by that "
                  "intent's steps, in one walk of the table for all of them";
          emitted.push_back(std::move(s));
          break;
        }
        const auto together = filled_column_group(spec, in.ordinal);
        if (together.size() < 2) {
          plan_add_column(in, projected, cfg, plan, emitted);
          break;
        }
        if (together.front()->body.contains("default") &&
            !together.front()->body["default"].is_null()) {
          plan_add_columns_defaulted(together, projected, cfg, plan, emitted);
        } else {
          plan_add_columns_filled(together, projected, cfg, plan, emitted);
        }
        bool applies = false;
        for (const auto& s : emitted) applies = applies || s.action == Action::kApply;
        for (std::size_t g = 1; g < together.size(); ++g) {
          planned_with[together[g]->ordinal] = in.ordinal;
          // Later intents plan against every column of the together, not only
          // the first, which is all the projection below would give them.
          if (applies) {
            json col = json::object();
            col["type"] = together[g]->body.value("type", "");
            col["not_null"] = true;
            projected.tables[in.qualified_table()]["columns"]
                            [together[g]->body.value("column", "")] = std::move(col);
          }
        }
        break;
      }
      case IntentKind::kCreateIndex: plan_create_index(in, projected, cfg, plan, emitted); break;
      case IntentKind::kBackfill:    plan_backfill(in, projected, cfg, plan, emitted); break;
      case IntentKind::kDropIndex:   plan_drop_index(in, projected, plan, emitted); break;
      case IntentKind::kSetNotNull:  plan_set_not_null(in, projected, plan, emitted); break;
      case IntentKind::kAddForeignKey: plan_add_foreign_key(in, projected, plan, emitted); break;
      case IntentKind::kAddExclusionConstraint:
        plan_add_exclusion_constraint(in, projected, plan, emitted); break;
      case IntentKind::kSetTextSearchMapping:
        plan_set_text_search_mapping(in, projected, plan, emitted); break;
      case IntentKind::kAddCheckConstraint:
        plan_add_check_constraint(in, projected, plan, emitted); break;
      case IntentKind::kDropConstraint:
        plan_drop_constraint(in, projected, plan, emitted); break;
      case IntentKind::kAlterColumnType:
        plan_alter_column_type(in, projected, plan, emitted); break;
      case IntentKind::kDropColumn:
        plan_drop_column(in, projected, plan, emitted); break;
      case IntentKind::kReplaceView:
        plan_replace_view(in, projected, plan, emitted); break;
      case IntentKind::kAddUniqueConstraint:
      case IntentKind::kAddPrimaryKey:
        plan_unique_like(in, projected, plan, emitted); break;
      case IntentKind::kAttachPartition:
        plan_attach_partition(in, projected, plan, emitted); break;
      case IntentKind::kDetachPartition:
        plan_detach_partition(in, projected, plan, emitted); break;
      case IntentKind::kRenameTable:
      case IntentKind::kRenameColumn:
      case IntentKind::kRenameConstraint:
        plan_rename(in, projected, plan, emitted); break;
      case IntentKind::kCreateTable:
        plan_create_table(in, projected, plan, emitted); break;
      case IntentKind::kDropTable:
        plan_drop_table(in, projected, plan, emitted); break;
      case IntentKind::kDeleteRows:
        plan_delete_rows(in, projected, cfg, plan, emitted); break;
      case IntentKind::kInsertRows:
        plan_insert_rows(in, projected, cfg, plan, emitted); break;
      case IntentKind::kUpdateRows:
        plan_update_rows(in, projected, cfg, plan, emitted); break;
      case IntentKind::kMergeRows:
        plan_merge_rows(in, projected, cfg, plan, emitted); break;
      case IntentKind::kCopyRows:
        plan_copy_rows(in, projected, cfg, plan, emitted); break;
      case IntentKind::kCreatePublication:
      case IntentKind::kAlterPublication:
      case IntentKind::kDropPublication:
      case IntentKind::kCreateSubscription:
      case IntentKind::kAlterSubscription:
      case IntentKind::kDropSubscription:
        plan_replication(in, projected, plan, emitted); break;
      case IntentKind::kCreateObject:
      case IntentKind::kDropObject:
        plan_generic_object(in, projected, plan, emitted); break;
      case IntentKind::kAlterObject:
      case IntentKind::kCreateTableAs:
      case IntentKind::kImportForeignSchema:
      case IntentKind::kSecurityLabel:
      case IntentKind::kAlterDefaultPrivileges:
        plan_final_kinds(in, projected, plan, emitted); break;
      case IntentKind::kCreateMaterializedView:
      case IntentKind::kCreateStatistics:
      case IntentKind::kDropStatistics:
      case IntentKind::kCreateRule:
      case IntentKind::kDropRule:
        plan_relation_extras(in, projected, plan, emitted); break;
      case IntentKind::kSetIdentity:
      case IntentKind::kDropExpression:
      case IntentKind::kSetColumnOptions:
      case IntentKind::kSetTableOptions:
      case IntentKind::kSetLogged:
      case IntentKind::kSetTablespace:
      case IntentKind::kSetAccessMethod:
      case IntentKind::kSetReplicaIdentity:
      case IntentKind::kClusterOn:
        plan_physical(in, projected, plan, emitted); break;
      case IntentKind::kAlterColumnDefault:
      case IntentKind::kDropNotNull:
      case IntentKind::kAlterSequence:
      case IntentKind::kAlterSchema:
      case IntentKind::kAlterExtension:
      case IntentKind::kAlterDomain:
      case IntentKind::kAlterFunction:
      case IntentKind::kAlterView:
      case IntentKind::kAlterPolicy:
      case IntentKind::kSetComment:
      case IntentKind::kSetOwner:
        plan_alter_misc(in, projected, plan, emitted); break;
      case IntentKind::kCreateSchema:
      case IntentKind::kDropSchema:
      case IntentKind::kCreateExtension:
      case IntentKind::kDropExtension:
      case IntentKind::kCreateType:
      case IntentKind::kDropType:
      case IntentKind::kAddEnumValue:
      case IntentKind::kCreateFunction:
      case IntentKind::kDropFunction:
      case IntentKind::kCreateSequence:
      case IntentKind::kDropSequence:
      case IntentKind::kDropView:
        plan_object(in, projected, plan, emitted); break;
      case IntentKind::kCreateTrigger:
      case IntentKind::kDropTrigger:
      case IntentKind::kSetRowSecurity:
      case IntentKind::kCreatePolicy:
      case IntentKind::kDropPolicy:
      case IntentKind::kSetTriggerState:
      case IntentKind::kGrant:
      case IntentKind::kRevoke:
        plan_security(in, projected, plan, emitted); break;
    }
    detail::take_weaker_lock_first(in, projected, emitted);
    detail::check_definitions_on_empty_copy(in, emitted);
    detail::lift_statement_timeout(emitted);
    detail::append_creation_comment(in, emitted);
    if (!emitted.empty()) project(in, emitted.front(), projected);

    for (auto& step : emitted) {
      step.ordinal = ordinal++;
      // The operations PostgreSQL documents as using maintenance_work_mem:
      // CREATE INDEX, VACUUM, and ALTER TABLE ADD FOREIGN KEY -- which is the
      // validation step add_foreign_key already emits. Marked here so the
      // executor applies it and the plan shows what it chose; a step that does
      // not use it must not carry it, or the number becomes decoration.
      if (maintenance_mb > 0 && step.action == Action::kApply) {
        const auto sql = detail::join(step.sql, " ");
        if (sql.find("CREATE INDEX") != std::string::npos ||
            sql.find("CREATE UNIQUE INDEX") != std::string::npos ||
            sql.find("VALIDATE CONSTRAINT") != std::string::npos ||
            (sql.find(" FOREIGN KEY ") != std::string::npos &&
             sql.find(" NOT VALID;") == std::string::npos) ||
            sql.find("ALTER COLUMN") != std::string::npos) {
          step.detail["maintenance_work_mem_mb"] = maintenance_mb;
          step.why += "; maintenance_work_mem raised to " +
                      std::to_string(maintenance_mb) +
                      "MB for this step (the configured ceiling divided by "
                      "max_concurrent_jobs)";
        }
      }
      // Grouping: consecutive required/optional steps share a transaction, and
      // anything forbidden, self-committing, or explicitly wanting its own
      // transaction forces a boundary.
      const bool boundary_before =
          step.own_transaction ||
          step.txn_class == TxnClass::kForbidden ||
          step.txn_class == TxnClass::kOwnTxnPerBatch ||
          previous == TxnClass::kForbidden ||
          previous == TxnClass::kOwnTxnPerBatch;
      if (!first && boundary_before) ++group;
      step.txn_group = group;
      previous = step.txn_class;
      first = false;
      plan.steps.push_back(std::move(step));
    }
  }

  // A CIC always gains a validity check. The tool must never report a
  // concurrent build as succeeded merely because the statement returned: it
  // can return, leave an invalid index, and that is a failure that looks like
  // a success (spike S5).
  std::vector<Step> with_verification;
  for (const auto& s : plan.steps) {
    with_verification.push_back(s);
    if (s.kind != "create_index" || s.action != Action::kApply) continue;
    if (s.txn_class != TxnClass::kForbidden) continue;
    Step v;
    v.ordinal = static_cast<int>(with_verification.size());
    v.txn_group = s.txn_group;
    v.kind = "verify_index_valid";
    v.txn_class = TxnClass::kOptional;
    v.lock = "none (catalog read)";
    v.why = "a concurrent build can return without error and leave an invalid index";
    v.detail = json{{"schema", s.detail.value("schema", "")},
                    {"index", s.detail.value("index", "")}};
    with_verification.push_back(std::move(v));
  }
  // Renumber so ordinals stay dense after the insertions.
  for (std::size_t i = 0; i < with_verification.size(); ++i) {
    with_verification[i].ordinal = static_cast<int>(i);
  }
  plan.steps = std::move(with_verification);

  plan.ok = plan.conflicts.empty();
  return plan;
}

inline std::string Plan::render() const {
  std::string out;
  out += "Plan for " + spec_id + "  (digest " + spec_digest.substr(0, 12) + "…)\n";
  if (!ok) {
    out += "\nREFUSED. Nothing will run.\n";
    for (const auto& c : conflicts) out += "  conflict: " + c + "\n";
    return out;
  }

  int current_group = -1;
  for (const auto& s : steps) {
    if (s.txn_group != current_group) {
      current_group = s.txn_group;
      std::string note = "atomic";
      if (s.txn_class == TxnClass::kForbidden) {
        note = "NOT atomic: cannot run inside a transaction block";
      } else if (s.txn_class == TxnClass::kOwnTxnPerBatch) {
        // "paced": false: what is tried first comes first, since this is the
        // line a reviewer reads first.
        note = s.detail.value("single_statement", false)
                   ? "one statement in one transaction; NOT atomic if it is cancelled: "
                     "then paced, many commits"
                   : "NOT atomic: paced, many commits";
      }
      out += "\n-- transaction group " + std::to_string(current_group) +
             " ---------------- " + note + " --\n";
    }
    out += " " + std::to_string(s.ordinal) + ". " + s.kind;
    if (s.action == Action::kSatisfied) out += "  [already satisfied]";
    if (s.action == Action::kConflict) out += "  [CONFLICT]";
    out += "\n";
    for (const auto& q : s.sql) out += "    " + q + "\n";
    if (!s.lock.empty()) out += "    lock: " + s.lock + "\n";
    if (!s.why.empty()) out += "    why:  " + s.why + "\n";
    if (s.detail.value("no_statement_timeout", false)) {
      out += "    time: no statement timeout: it takes as long as the table is large, "
             "and statement_timeout_ms is lifted for it\n";
    }
  }
  for (const auto& w : warnings) out += "\n warn: " + w + "\n";
  // Not part of planDigest (see Plan::advisories), and labelled so a reader
  // comparing two renderings knows these lines may differ between them.
  for (const auto& a : advisories) out += "\n note: " + a + "\n";
  // Prerequisites last and set apart, because they are the only lines here
  // that ask somebody to go and DO something -- often on another machine --
  // rather than to know something.
  if (!prerequisites.empty()) {
    out += "\n-- before this can run ------------------------------------------\n";
    for (const auto& p : prerequisites) {
      out += std::string(p.value("blocking", false) ? " REQUIRED  " : " advised  ") +
             p.value("kind", "") + ": " + p.value("target", "") + "\n" +
             "    where:  " + p.value("where", "") + "\n" +
             "    needs:  " + p.value("requirement", "") + "\n" +
             "    check:  " + p.value("verify", "") + "\n";
    }
  }
  return out;
}

}  // namespace pglaswell
