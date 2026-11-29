#pragma once

// Unattended deployment: apply everything a repository has pending, in order,
// and exit with a code.
//
// WHY THIS EXISTS, AND WHY IT IS NOT A SECOND SURFACE.
//
// The MCP server was the only way to drive a migration, which quietly made an
// agent a *requirement* for deploying rather than a convenience for authoring
// one. That is the wrong dependency for a tool whose job runs on a release
// pipeline at four in the morning. Nothing about the decisions needs an agent,
// and the reason is worth stating precisely, because the opposite is the
// natural assumption:
//
//   PACING is measured, not decided. The executor commits on a lock waiter, on
//   an interval or on a row cap, and the observer sets `throttled` from the
//   transitive waiter count and cancels a batch that starves one past
//   max_waiter_wait_ms. No caller is consulted; there is nothing to consult
//   about.
//
//   ORDERING is declared, not decided. `depends_on` is a field of the signed
//   spec -- business ordering that no measurement can derive, written down by
//   the author and covered by the signature.
//
//   CONCURRENCY is already conservative. repository.h's parallel_subsets()
//   denies concurrency on a shared relation, which is decidable, AND on
//   incomplete evidence, which is the case that matters: an opaque trigger
//   function can write any table at all, so a migration whose relation list
//   cannot be proven complete is never grouped with another. The grouping a
//   repository reports is therefore already the safe one.
//
// So the agent was never load-bearing for safety. Its role in listMigrations is
// to override the grouping UPWARD -- to say "these two are independent, I know
// the business fact the catalog cannot show you" -- which is an optimisation,
// not a correctness requirement. This runner simply honours what was derived,
// which is the conservative choice by construction, and advisory locks still
// refuse an unsafe overlap whatever anybody decided.
//
// What it therefore does NOT do, deliberately: it never widens a group, never
// reorders a level, and never runs an `undecided` pair together. Where the
// repository declined to prove independence, this waits.
//
// It is not a general CLI. There are no per-tool subcommands and no second
// argument surface to keep in step: it drives the same tools.h entry points the
// MCP server drives, in the one sequence a deployment needs.

#include <cmath>
#include <map>
#include <chrono>
#include <fstream>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "tools.h"
#include "signals.h"

namespace pglaswell {

struct DeployOptions {
  // One entry per --repo. Several are applied as ONE repository: the union is
  // ordered as a single graph, so depends_on crosses between projects.
  std::vector<std::string> repos;
  // Kept for callers that set a single directory directly, the tests among
  // them. Folded into `repos` at the point of use rather than at assignment,
  // so neither field has to know about the other.
  std::string repo;
  // A manifest naming the sources, and saying whether they are all of them.
  std::string manifest;
  bool dry_run = false;      // plan everything, apply nothing
  // --dry-run=chain: rehearse every pending specification in order, each on top
  // of the ones before it, all rolled back. Holds every lock until the end, so
  // it is for an empty database or a restored copy -- see ChainRehearsal.
  bool chain = false;
  bool status_only = false;  // report what is pending, change nothing
  int poll_ms = 500;
  // The first progress line of a running walk; each later one after twice as
  // long, up to ten minutes.
  int progress_first_s = 10;
  std::ostream* out = &std::cout;
};

// Exit codes, chosen so a pipeline can branch on them rather than parse text.
enum class DeployResult {
  kOk = 0,            // nothing pending, or everything applied
  kRefused = 1,       // a plan was refused, a spec untrusted, a job failed
  kRepoProblem = 2,   // drift, an unreadable spec, a broken dependency
  kConfigProblem = 3, // no connection, no repository, nothing to work with
  // --dry-run=chain only: nothing failed, and a specification could not be
  // rehearsed to its end. Not a refusal -- a script that applies after a clean
  // rehearsal has to be able to tell "this plan is wrong" from "this plan
  // could not be tried here", which exit 1 for both made impossible.
  kIncomplete = 4,
  kInterrupted = 130  // SIGINT or SIGTERM: the running jobs were stopped first
};

namespace detail {

inline bool is_terminal(const std::string& state) {
  return state == "succeeded" || state == "failed" || state == "cancelled" ||
         state == "interrupted" || state == "aborted_contention";
}

inline json read_spec_file(const std::string& path) {
  std::ifstream in(path);
  if (!in) throw std::runtime_error("cannot read " + path);
  return json::parse(in);
}

}  // namespace detail

namespace detail {
// One line for a walk that is still running, from what jobStatus says of it.
inline std::string progress_line(const std::string& id, const json& b) {
  const auto span = [](long long s) {
    if (s >= 3600) return std::to_string(s / 3600) + " h " + std::to_string((s % 3600) / 60) + " min";
    if (s >= 60) return std::to_string(s / 60) + " min";
    return std::to_string(s) + " s";
  };
  // By how much a table's heap has grown, where jobStatus gives it: what tells
  // a long statement from a stuck one.
  const auto growth = [](const json& of) -> std::string {
    if (!of.contains("tableBytesGrown")) return "";
    const double grown = std::stod(of.value("tableBytesGrown", "0"));
    char text[32];
    if (grown >= 1024.0 * 1024.0 * 1024.0) {
      std::snprintf(text, sizeof text, "%.1f GB", grown / (1024.0 * 1024.0 * 1024.0));
    } else {
      std::snprintf(text, sizeof text, "%.0f MB", grown / (1024.0 * 1024.0));
    }
    return std::string("; the table has grown ") + text + " since it began";
  };
  // A step that is not a walk: it runs, and that is all that can be said --
  // but for an unpaced insert_rows, whose table can be watched growing.
  if (b.contains("kind")) {
    std::string out = "  " + id + ": step " + std::to_string(b.value("ordinal", 0)) + " (" +
                      b.value("kind", "") + "): has run " +
                      span(b.value("elapsedSeconds", 0LL)) +
                      "; it reports no progress of its own" + growth(b);
    if (b.contains("tableGrowth")) {
      out += "; its table was created or altered in this transaction, so its growth "
             "cannot be read from outside";
    }
    return out;
  }
  // The one statement of a "paced": false fill has no rows to count yet.
  if (b.value("singleStatement", false)) {
    return "  " + id + ": step " + std::to_string(b.value("ordinal", 0)) +
           ": the one statement has run " + span(b.value("elapsedSeconds", 0LL)) +
           "; it reports no progress of its own" + growth(b);
  }
  const auto grouped = [](const std::string& digits) {
    std::string o;
    for (std::size_t i = 0; i < digits.size(); ++i) {
      if (i != 0 && (digits.size() - i) % 3 == 0) o += ',';
      o += digits[i];
    }
    return o;
  };
  std::string out = "  " + id + ": step " + std::to_string(b.value("ordinal", 0)) + ": " +
                    grouped(b.value("rowsDone", "0")) + " rows written, " +
                    grouped(std::to_string(static_cast<long long>(b.value("rowsPerSecond", 0.0)))) +
                    " rows/s";
  if (b.contains("fractionWalked")) {
    out += "; about " + std::to_string(static_cast<int>(std::round(b.value("percent", 0.0)))) +
           "% of the table walked";
    if (b.contains("secondsRemaining")) {
      out += ", about " + span(static_cast<long long>(b.value("secondsRemaining", 0.0))) + " left";
    }
    out += " (by the table's statistics)";
  }
  return out;
}
}  // namespace detail

class Deployment {
 public:
  Deployment(ToolContext& ctx, DeployOptions opts)
      : ctx_(ctx), opts_(std::move(opts)) {}

  DeployResult run() {
    auto& out = *opts_.out;

    json dirs = json::array();
    for (const auto& r : opts_.repos) dirs.push_back(r);
    if (!opts_.repo.empty()) dirs.push_back(opts_.repo);
    json listing_args{{"directories", dirs}};
    if (!opts_.manifest.empty()) listing_args["manifest"] = opts_.manifest;
    const auto listing = list_migrations(ctx_, listing_args);
    if (listing.contains("error")) {
      out << "error: " << listing["error"].get<std::string>() << "\n";
      if (listing.contains("hint")) out << "  " << listing["hint"].get<std::string>() << "\n";
      return DeployResult::kConfigProblem;
    }

    // A repository problem is not a migration failure and must not be reported
    // as one. A spec edited after it was applied means the database no longer
    // matches the file that claims to describe it -- there is nothing to apply
    // and nothing to retry, and a pipeline should stop rather than proceed.
    const auto problems = listing.value("problems", json::array());
    if (!problems.empty()) {
      out << "repository problems, nothing applied:\n";
      for (const auto& p : problems) out << "  - " << p.get<std::string>() << "\n";
      return DeployResult::kRepoProblem;
    }
    for (const auto& n : listing.value("notes", json::array())) {
      out << "  note: " << n.get<std::string>() << "\n";
    }

    std::map<std::string, json> by_id;
    int pending = 0, retry = 0, held = 0, elsewhere = 0;
    for (const auto& m : listing.value("migrations", json::array())) {
      by_id[m.value("specId", "")] = m;
      const auto status = m.value("status", "");
      if (status == "pending") ++pending;
      // A spec whose last job FAILED is not done, and is run again. The
      // repository already classed it as runnable; this loop used to act on
      // "pending" alone, so a failed migration was listed with no status, not
      // counted, not run, and the deployment exited 0 -- measured: a
      // shard-confined backfill that failed on one tenant left 400 of 800 rows
      // undone, and every later run reported "0 pending" and succeeded.
      //
      // Running it again is what the executor was built for: resume_cursor
      // selects a failed, cancelled or interrupted job's cursor on purpose, so
      // a paced walk continues from its last COMMITTED batch rather than from
      // the top, and the backfill's own predicate makes rows already done
      // invisible either way.
      if (status == "failed") ++retry;
      if (status == "held_for_release" || status == "held_for_epoch") ++held;
      if (status == "retired_epoch") ++elsewhere;
      if (status == "wrong_environment" || status == "wrong_database") ++elsewhere;
    }

    report_plan(out, listing, pending);
    if (retry > 0) {
      out << "  " << retry << " migration" << (retry == 1 ? "" : "s")
          << " failed on an earlier run and will be retried; a paced walk "
             "resumes from its last committed batch:\n";
      for (const auto& m : listing.value("migrations", json::array())) {
        if (m.value("status", "") == "failed") {
          out << "    " << m.value("specId", "") << "\n";
        }
      }
    }
    // Held and not-for-here are reported and are NOT failures. A deployment
    // that skips them has done its job: the first is waiting on an approval
    // this database has not been given, the second belongs to another
    // database. Exiting non-zero on either would make a correct run look like
    // a broken one, and a pipeline would learn to ignore the code.
    for (const auto& m : listing.value("migrations", json::array())) {
      const auto status = m.value("status", "");
      if (status == "held_for_release" || status == "held_for_epoch" ||
          status == "retired_epoch" || status == "wrong_environment" ||
          status == "wrong_database") {
        out << "  " << m.value("specId", "") << ": " << status;
        if (m.contains("error")) {
          out << " -- " << m["error"].get<std::string>();
        }
        out << "\n";
      }
    }
    if (held || elsewhere) {
      out << "  (" << held << " held, " << elsewhere
          << " for another database or environment)\n";
    }
    // --status reports; it does not pass judgement. But a failed migration is
    // unfinished work, and a status run that exits 0 over it tells a pipeline
    // the database is where the repository says it should be when it is not.
    if (opts_.status_only) {
      return retry > 0 ? DeployResult::kRefused : DeployResult::kOk;
    }
    if (pending + retry == 0) return DeployResult::kOk;
    if (opts_.chain) return run_chain(out, listing, by_id);

    // Levels run in order; within a level, groups run one after another,
    // because parallel_subsets() puts two migrations in DIFFERENT groups
    // exactly when it could not prove they may share a moment. Within one
    // group, everything may run at once.
    for (const auto& level : listing.value("order", json::array())) {
      for (const auto& group : level.value("groups", json::array())) {
        std::vector<std::string> ids;
        for (const auto& s : group.value("specs", json::array())) {
          const auto id = s.get<std::string>();
          if (!by_id.count(id)) continue;
          const auto st = by_id[id].value("status", "");
          if (st == "pending" || st == "failed") ids.push_back(id);
        }
        if (ids.empty()) continue;
        const auto r = run_group(out, ids, by_id);
        if (r != DeployResult::kOk) return r;
      }
    }

    out << (opts_.dry_run
                ? "dry run complete: every pending migration planned\n"
                : "applied " + std::to_string(pending + retry) + " migration(s)" +
                      (retry > 0 ? " (" + std::to_string(retry) + " retried)"
                                 : std::string()) +
                      "\n");
    return DeployResult::kOk;
  }

 private:
  void report_plan(std::ostream& out, const json& listing, int pending) const {
    out << "repository " << opts_.repo << ": " << pending << " pending\n";
    // Which databases this deployment touches, named up front: a run that
    // reaches two servers should say so before it reaches either.
    std::set<std::string> connections;
    for (const auto& m : listing.value("migrations", json::array())) {
      const auto st = m.value("status", "");
      if (st == "pending" || st == "failed") {
        connections.insert(m.value("connection", ""));
      }
    }
    if (connections.size() > 1) {
      // CONNECTIONS, which is what this set counts. Two of them may name one
      // database -- a role that owns the DDL beside the one the application
      // uses -- and calling that "2 databases" asserts the very thing the
      // grouping had to stop assuming.
      out << "  across " << connections.size() << " connection"
          << (connections.size() == 1 ? "" : "s") << ":";
      for (const auto& c : connections) out << " " << c;
      out << "\n";
    }
    int level_no = 0;
    for (const auto& level : listing.value("order", json::array())) {
      ++level_no;
      for (const auto& group : level.value("groups", json::array())) {
        const auto specs = group.value("specs", json::array());
        if (specs.size() > 1) {
          out << "  level " << level_no << ": " << specs.size()
              << " concurrent (" << join_specs(specs) << ")\n";
        } else if (!specs.empty()) {
          out << "  level " << level_no << ": " << specs[0].get<std::string>() << "\n";
        }

      }
      // Named, not hidden. This is the one place a human or an agent could do
      // better than this runner, and saying so is the honest report.
      for (const auto& u : level.value("undecided", json::array())) {
        out << "    serialised: " << u.get<std::string>() << "\n";
      }
    }
  }

  static std::string join_specs(const json& specs) {
    std::string s;
    for (const auto& x : specs) {
      if (!s.empty()) s += ", ";
      s += x.get<std::string>();
    }
    return s;
  }

  // Every pending specification, in dependency order, each rehearsed on top of
  // the ones before it and all of it rolled back. See ChainRehearsal for why this
  // is its own mode and not what --dry-run does.
  //
  // It does NOT stop at the first failure: a rolled-back specification is
  // reported and the chain goes on, so one pass shows every independent
  // problem. What it will not do is rehearse something that depends on a
  // failure -- that would report a missing table the failure explains, and send
  // someone to debug the wrong specification.
  DeployResult run_chain(std::ostream& out, const json& listing,
                         std::map<std::string, json>& by_id) {
    out << "rehearsing the chain: each specification on top of the ones before "
           "it, in one transaction per database, all rolled back\n";
    ChainRehearsal chain(ctx_);
    std::set<std::string> broken;  // failed, incomplete, or blocked by either
    int rehearsed = 0, failed = 0, incomplete = 0, blocked = 0;
    for (const auto& level : listing.value("order", json::array())) {
      for (const auto& group : level.value("groups", json::array())) {
        for (const auto& s : group.value("specs", json::array())) {
          const auto id = s.get<std::string>();
          if (!by_id.count(id)) continue;
          const auto st = by_id[id].value("status", "");
          if (st != "pending" && st != "failed") continue;

          std::string cause;
          for (const auto& d : by_id[id].value("dependsOn", json::array())) {
            if (d.is_string() && broken.count(d.get<std::string>())) {
              cause = d.get<std::string>();
              break;
            }
          }
          if (!cause.empty()) {
            out << "  " << id << ": not rehearsed -- depends on " << cause
                << ", which did not rehearse cleanly\n";
            broken.insert(id);
            ++blocked;
            continue;
          }

          json spec;
          try {
            spec = detail::read_spec_file(by_id[id].value("path", ""));
          } catch (const std::exception& e) {
            out << "  " << id << ": " << e.what() << "\n";
            return DeployResult::kRepoProblem;
          }
          const auto result = chain.rehearse(spec, by_id[id].value("connection", ""));
          const auto r = result.value("rehearsal", json::object());
          const auto outcome = r.value("outcome", "");
          if (outcome == "rehearsed") {
            out << "  " << id << ": rehearsed, "
                << result.value("steps", json::array()).size() << " step(s)";
            // Three things a reader must not take for one another: a step that
            // cannot be tried in a transaction, a row statement that was only
            // planned, and a row statement that was run.
            const auto unverified = r.value("unverifiedSteps", json::array());
            const auto planned = r.value("plannedNotExecuted", json::array());
            const auto executed = r.value("rowStatementsExecuted", json::array());
            const auto other = unverified.size() > planned.size()
                                   ? unverified.size() - planned.size() : 0;
            if (other != 0) out << ", " << other << " not checkable in a transaction";
            if (!executed.empty()) {
              out << ", " << executed.size() << " row statement(s) executed";
            }
            if (!planned.empty()) {
              out << ", " << planned.size() << " row statement(s) planned, not executed";
            }
            out << "\n";
            ++rehearsed;
            continue;
          }
          broken.insert(id);
          if (outcome == "incomplete") {
            out << "  " << id << ": incomplete -- " << r.value("reason", "") << "\n";
            // The step, its statement and the server's answer: what a reader
            // needs to tell a gap the rehearsal made from a defect in the plan.
            if (r.contains("failedStep")) {
              const auto& f = r["failedStep"];
              out << "      step " << f.value("step", -1) << " failed\n"
                  << "      statement: " << f.value("statement", "") << "\n"
                  << "      server:    " << f.value("sqlstate", "") << " "
                  << f.value("message", "") << "\n";
              std::string skipped;
              for (const auto& sk : r.value("skippedBefore", json::array())) {
                if (!skipped.empty()) skipped += ", ";
                const auto of = sk.value("spec", "");
                skipped += (of == id ? std::string() : of + " ") + "step " +
                           std::to_string(sk.value("step", -1));
              }
              if (!skipped.empty()) {
                out << "      skipped before it, as a transaction cannot run them: "
                    << skipped << "\n";
              }
            }
            if (r.contains("timedOutAtStep")) {
              out << "      stopped at step " << r.value("timedOutAtStep", -1) << "\n";
            }
            if (r.contains("lockUnavailableAtStep")) {
              out << "      stopped at step " << r.value("lockUnavailableAtStep", -1) << "\n";
            }
            ++incomplete;
            continue;
          }
          ++failed;
          if (outcome == "failed") {
            out << "  " << id << ": not accepted\n      "
                << result.value("error", "") << "\n";
            for (const auto& d : r.value("problemDetail", json::array())) {
              out << "      statement: " << d.value("statement", "") << "\n"
                  << "      server:    " << d.value("sqlstate", "") << " "
                  << d.value("message", "") << "\n";
            }
            continue;
          }
          // Refused before anything ran: the plan's conflicts, or an error.
          report_plan_outcome(out, id, result);
        }
      }
    }
    chain.end();
    out << "chain: " << rehearsed << " rehearsed, " << failed << " failed, "
        << incomplete << " incomplete, " << blocked
        << " not rehearsed because of those -- nothing was committed\n";
    // A failure is a refusal whatever else happened. With none, what could
    // not be rehearsed to its end -- and what waited on it -- is "incomplete",
    // with a code of its own.
    if (failed != 0) return DeployResult::kRefused;
    return (incomplete + blocked) == 0 ? DeployResult::kOk : DeployResult::kIncomplete;
  }

  DeployResult run_group(std::ostream& out, const std::vector<std::string>& ids,
                         std::map<std::string, json>& by_id) {
    // Never more at once than the connection budget allows. tools.h refuses a
    // start past max_concurrent_jobs, which is right for a caller that asked
    // for one too many; here it would be a self-inflicted failure, so the
    // runner waits for a slot instead of asking for one it cannot have.
    const int cap = ctx_.registry.get(ctx_.registry.default_name())
                        .executor.max_concurrent_jobs;

    std::vector<std::pair<std::string, std::string>> running;  // id -> jobId
    std::size_t next = 0;
    while (next < ids.size() || !running.empty()) {
      while (next < ids.size() && static_cast<int>(running.size()) < cap) {
        if (signals::received() != 0) break;  // nothing further is started
        const auto& id = ids[next++];
        json spec;
        try {
          spec = detail::read_spec_file(by_id[id].value("path", ""));
        } catch (const std::exception& e) {
          // Drained like the other two ways out. The file parsed during the
          // scan and does not now, so something changed the repository under a
          // running deployment -- which makes this the LEAST safe moment to
          // walk away from migrations still writing. join_all() in main would
          // still let them finish, so nothing is corrupted either way; what
          // was lost is the record. Their outcome never reached the log, and
          // exit 2 was printed while they were mid-flight, so the deployment
          // reported a repository problem and said nothing about the
          // migrations it had already started.
          out << "  " << id << ": " << e.what() << "\n";
          drain(out, running);
          return DeployResult::kRepoProblem;
        }

        if (opts_.dry_run) {
          // No drain: a dry run starts nothing, so `running` is empty here by
          // construction. Said rather than left to be noticed, because every
          // other exit from this loop drains and a reader is owed the reason
          // this one does not.
          const auto connection = by_id[id].value("connection", "");
          json plan_args{{"spec", spec}};
          if (!connection.empty()) plan_args["connection"] = connection;
          const auto plan = plan_migration_tool(ctx_, plan_args);
          const auto outcome = report_plan_outcome(out, id, plan);
          if (outcome != DeployResult::kOk) return outcome;
          continue;
        }

        // Routed to the connection the listing says this specification runs
        // against, which need not be the one the deployment was pointed at. A
        // dependency may cross databases; a change may not.
        const auto connection = by_id[id].value("connection", "");
        json start_args{{"spec", spec}};
        if (!connection.empty()) start_args["connection"] = connection;
        const auto started = start_migration(ctx_, start_args);
        if (!started.value("accepted", false)) {
          // `accepted` is false for two different reasons and they read very
          // differently to whoever is looking at a failed deployment: the plan
          // was refused, or the specification was not trusted. On a refusal
          // startMigration returns the WHOLE plan, conflicts included, so the
          // reason is already here and only has to be printed. Reporting a bare
          // "not accepted" -- which this did until a real repository was pointed
          // at it -- throws away the one thing this tool exists to say.
          report_not_accepted(out, id, started);
          drain(out, running);
          return DeployResult::kRefused;
        }
        // What the start found in the ledger and set right, or has to say
        // about an earlier form of this specification.
        for (const auto& j : started.value("interruptedJobsMarked", json::array())) {
          out << "  note: job " << j.value("jobId", "") << " of " << j.value("specId", "")
              << ", started " << j.value("startedAt", "")
              << ", was still recorded as running and its session is gone. "
                 "Marked interrupted; its cursor is kept.\n";
        }
        for (const auto& f : started.value("earlierForms", json::array())) {
          out << "  note: an earlier form of " << id << " ("
              << f.value("specDigest", "").substr(0, 12) << "…) was started by job "
              << f.value("jobId", "") << " at " << f.value("startedAt", "")
              << " and did not finish (" << f.value("state", "") << "), after writing "
              << f.value("rowsWritten", 0LL)
              << " rows. Its cursor is not used: the specification has changed.\n";
        }
        out << "  " << id << ": started (" << started.value("jobId", "") << ")\n";
        // The rehearsal ran BEFORE the job exists, with real locks on the live
        // schema, and laswell.job.started_at is after it. Said here so the time
        // is somewhere a reader of the deployment looks.
        report_rehearsal(out, started);
        running.emplace_back(id, started.value("jobId", ""));
      }

      if (stop_on_signal(out)) {
        drain(out, running);
        return DeployResult::kInterrupted;
      }
      if (running.empty()) continue;
      std::this_thread::sleep_for(std::chrono::milliseconds(opts_.poll_ms));

      for (auto it = running.begin(); it != running.end();) {
        const auto st = snapshot(it->second);
        const auto state = st.value("state", "");
        if (!detail::is_terminal(state)) {
          report_progress(out, it->first, it->second, st);
          ++it;
          continue;
        }
        out << "  " << it->first << ": " << state << "\n";
        if (state != "succeeded") {
          report_failure(out, st);
          running.erase(it);
          drain(out, running);
          return DeployResult::kRefused;
        }
        it = running.erase(it);
      }
    }
    return DeployResult::kOk;
  }

  // Never walk away from a job that is still running. Returning early left the
  // worker mid-migration while the process tore down around it -- the ledger
  // would have been correct and the deployment log would have been silent about
  // a migration that was still writing. Whatever went wrong elsewhere, what is
  // already in flight gets watched to its end and reported.
  void drain(std::ostream& out,
             std::vector<std::pair<std::string, std::string>>& running) {
    if (running.empty()) return;
    out << "  waiting for " << running.size()
        << " migration(s) already running before stopping\n";
    while (!running.empty()) {
      stop_on_signal(out);
      std::this_thread::sleep_for(std::chrono::milliseconds(opts_.poll_ms));
      for (auto it = running.begin(); it != running.end();) {
        const auto st = snapshot(it->second);
        const auto state = st.value("state", "");
        if (!detail::is_terminal(state)) {
          report_progress(out, it->first, it->second, st);
          ++it;
          continue;
        }
        out << "  " << it->first << ": " << state << "\n";
        if (state != "succeeded") report_failure(out, st);
        it = running.erase(it);
      }
    }
  }

  // SIGINT or SIGTERM (signals.h). The jobs are asked to stop as cancelJob
  // asks -- a walk commits the batch it is in and its cursor, a statement in
  // flight is cancelled -- and are then waited for like any others, so each
  // one's end is written to the ledger and to this log. True from the first
  // signal on; says so once.
  bool stop_on_signal(std::ostream& out) {
    const int sig = signals::received();
    if (sig == 0) return false;
    if (!stop_said_) {
      stop_said_ = true;
      const int asked = ctx_.jobs ? signals::stop_jobs(*ctx_.jobs) : 0;
      out << "  " << (sig == SIGTERM ? "SIGTERM" : "SIGINT") << ": " << asked
          << " running migration(s) asked to stop; nothing further is started. "
             "A second signal ends this process at once.\n" << std::flush;
    }
    return true;
  }
  bool stop_said_ = false;

  // A line for a walk that is still running: how many rows, how fast, and how
  // long it has left where that can be estimated. A deployment said nothing
  // between starting a job and its end, and a walk at 1 850 rows a second over
  // 27 million rows was found by sampling the ledger by hand.
  //
  // At 10 s, then 20, 40 and so on up to every 10 minutes: the rate is on the
  // page three times in the first minute, where a plan can still be changed,
  // and a walk of hours adds a few dozen lines to the log and not hundreds.
  void report_progress(std::ostream& out, const std::string& id, const std::string& job_id,
                       const json& st) {
    // A step that is not the walk "backfill" describes -- a validation, a
    // constraint's build, an index -- has a line of its own: that it runs, and
    // for how long. A walk's figures stay in jobStatus after the walk ends, so
    // the running step decides which of the two is current.
    const json none = json::object();
    const auto& walk = st.contains("backfill") && st["backfill"].is_object() ? st["backfill"] : none;
    const auto& running = st.contains("runningStep") && st["runningStep"].is_object()
                              ? st["runningStep"] : none;
    const bool other = !running.empty() &&
                       running.value("ordinal", 0) != walk.value("ordinal", -1);
    const auto& b = other ? running : walk;
    // The one statement and the walk that may follow it are counted apart, so
    // a walk begun after an hour's statement still says its rate at 10 s.
    const bool one = b.value("singleStatement", false) && b.contains("elapsedSeconds");
    if (!other && !one && !b.contains("rowsPerSecond")) return;
    const auto now = std::chrono::steady_clock::now();
    auto& p = progress_[job_id + "/" + std::to_string(b.value("ordinal", 0)) + (one ? "/one" : "")];
    if (p.interval_s == 0) {
      p.interval_s = opts_.progress_first_s;
      p.next = now + std::chrono::seconds(p.interval_s);
    }
    if (now < p.next) return;
    p.interval_s = std::min(p.interval_s * 2, 600);
    p.next = now + std::chrono::seconds(p.interval_s);

    out << detail::progress_line(id, b) << "\n" << std::flush;
  }

  struct Progress {
    int interval_s = 0;
    std::chrono::steady_clock::time_point next;
  };
  std::map<std::string, Progress> progress_;

  // What the server said, when a dry run is what refused the plan.
  //
  // This existed in the JSON as dryRun.problemDetail and was printed nowhere:
  // the deployment binary showed "the plan failed when applied to a rolled-back
  // transaction" and stopped, so a CREATE EXTENSION that PostgreSQL rejected
  // for naming a schema looked like a tool defect. The check is the good part;
  // discarding its finding was the defect.
  void report_dry_run_problems(std::ostream& out, const json& plan) const {
    const auto dry = plan.value("dryRun", json::object());
    for (const auto& d : dry.value("problemDetail", json::array())) {
      const auto stmt = d.value("statement", "");
      const auto state = d.value("sqlstate", "");
      if (!stmt.empty()) out << "      statement: " << stmt << "\n";
      // PostgreSQL's answer can carry its own HINT: or DETAIL: lines. They are
      // worth printing -- the hint is often the fix -- but they arrive as one
      // string with newlines in it, which would break out of this block's
      // margin. Indent every continuation to line up under the first.
      std::string msg = d.value("message", "");
      for (std::size_t i = msg.find('\n'); i != std::string::npos;
           i = msg.find('\n', i + 18)) {
        msg.replace(i, 1, "\n                 ");
      }
      out << "      server:    " << (state.empty() ? "" : state + " ") << msg
          << "\n";
    }
  }

  void report_not_accepted(std::ostream& out, const std::string& id,
                           const json& started) const {
    const auto conflicts = started.value("conflicts", json::array());
    if (!conflicts.empty()) {
      out << "  " << id << ": REFUSED\n";
      for (const auto& c : conflicts) {
        out << "      " << c.get<std::string>() << "\n";
      }
      return;
    }
    out << "  " << id << ": not accepted\n";
    if (started.contains("error")) {
      out << "      " << as_text(started["error"]) << "\n";
    }
    report_dry_run_problems(out, started);
    if (started.contains("hint")) {
      out << "      " << as_text(started["hint"]) << "\n";
    }
    // A trust failure says which gate refused, and that is the whole answer.
    for (const char* gate : {"clientTrust", "databaseTrust"}) {
      if (started.contains(gate) && started[gate].is_object() &&
          !started[gate].value("accepted", true)) {
        out << "      " << gate << ": "
            << started[gate].value("reason", "refused") << "\n";
      }
    }
  }

  // job_status answers about EVERY job it knows and puts the state inside
  // `jobs`, not at the top level -- it was built for an agent asking "what is
  // happening", not for a caller waiting on one id. Reading `state` off the
  // envelope silently yields "", which is never terminal, so the runner applied
  // a migration and then polled forever. Found by pointing it at a real
  // repository; unit-testable now that it is one function.
  json snapshot(const std::string& job_id) {
    const auto st = job_status(ctx_, json{{"jobId", job_id}});
    for (const auto& j : st.value("jobs", json::array())) {
      if (j.value("jobId", "") == job_id) return j;
    }
    return json::object();
  }

  // A refusal arrives in one of two shapes and only one of them was printed.
  // A plan that was built and rejected carries `conflicts`; a spec that never
  // got as far as a plan -- an untrusted signature, either gate -- carries
  // `error` and `hint` instead, and this printed "REFUSED" followed by an
  // empty conflict list. The spec id, the word, and nothing else: the reason
  // was sitting in `error` the whole time.
  //
  // Still exit 1 in both cases, which is the documented contract: "a plan was
  // refused, a specification was untrusted, or a job failed". The exit code
  // was never the defect here. A configuration fault cannot reach this point,
  // because the listing above already needed the connection and the
  // repository -- measured: pg_laswell against a dead port never gets here,
  // it exits 3 from main's handler before the first spec is read.
  DeployResult report_plan_outcome(std::ostream& out, const std::string& id,
                                   const json& plan) const {
    if (plan.contains("error")) {
      // "not accepted", matching the apply path: this is the same condition
      // reported by the same tool, and two words for it read as two outcomes.
      // REFUSED below is a plan that was built and rejected on its conflicts,
      // which is a different thing and keeps the stronger word.
      out << "  " << id << ": not accepted\n";
      out << "      " << as_text(plan["error"]) << "\n";
      report_dry_run_problems(out, plan);
      if (plan.contains("hint")) out << "      " << as_text(plan["hint"]) << "\n";
      return DeployResult::kRefused;
    }
    if (!plan.value("ok", false)) {
      out << "  " << id << ": REFUSED\n";
      for (const auto& c : plan.value("conflicts", json::array())) {
        out << "      " << c.get<std::string>() << "\n";
      }
      report_advisories(out, plan);
      return DeployResult::kRefused;
    }
    out << "  " << id << ": " << plan.value("steps", json::array()).size()
        << " step(s), plan " << plan.value("planDigest", "").substr(0, 12) << "\n";
    for (const auto& w : plan.value("warnings", json::array())) {
      out << "      warning: " << w.get<std::string>() << "\n";
    }
    report_advisories(out, plan);
    return DeployResult::kOk;
  }

  // Advisories: shown, and outside planDigest (Plan::advisories) -- facts that
  // move on their own, such as a scheduled job edited by hand since it was
  // applied. Absent from a plan that has none.
  static void report_advisories(std::ostream& out, const json& plan) {
    for (const auto& a : plan.value("advisories", json::array())) {
      out << "      note: " << a.get<std::string>() << "\n";
    }
  }

  // A json value as one line of text, whatever shape it arrived in.
  //
  // `error` is a string on some paths and an OBJECT on others -- a failed job
  // carries {"error": "...", "hint": "..."} -- and get<std::string>() on the
  // object THROWS. That threw out of Deployment::run(), which nothing caught
  // until main, so a migration failing at runtime crashed the deployment
  // instead of reporting it: the one thing this binary exists to do, defeated
  // by the shape of the message it was trying to print.
  static std::string as_text(const json& v) {
    if (v.is_string()) return v.get<std::string>();
    if (v.is_object()) {
      // The two keys the tool actually writes, in the order a reader wants
      // them; anything else is dumped whole rather than dropped.
      std::string out;
      for (const char* k : {"error", "hint"}) {
        if (v.contains(k) && v[k].is_string()) {
          if (!out.empty()) out += " -- ";
          out += v[k].get<std::string>();
        }
      }
      return out.empty() ? v.dump() : out;
    }
    return v.dump();
  }

  static void report_rehearsal(std::ostream& out, const json& started) {
    const json dry = started.value("dryRun", json::object());
    if (!dry.value("ran", false)) return;
    out << "      rehearsed first, in a transaction rolled back: "
        << dry.value("durationMs", 0LL) << " ms";
    const json why = dry.value("unverifiedWhy", json::object());
    if (!why.empty()) {
      out << "; " << why.size() << " step(s) not run there";
    }
    out << "\n";
    for (const auto& [ordinal, reason] : why.items()) {
      out << "        step " << ordinal << ": " << reason.get<std::string>() << "\n";
    }
  }

  static void report_failure(std::ostream& out, const json& st) {

    // The ledger has the statement; this says where to look rather than
    // reprinting it, because a deployment log is not the place a failure is
    // diagnosed and pretending otherwise encourages reading the wrong thing.
    if (st.contains("error")) {
      out << "      " << as_text(st["error"]) << "\n";
    }
    // What a module found left behind after the failure (executor.h,
    // left_behind): on Citus, prepared transactions still on the nodes. This
    // IS printed here, gids and all, because it is not in laswell.step and it
    // is what someone has to act on next.
    if (st.contains("error") && st["error"].is_object()) {
      const auto& e = st["error"];
      // Copies, not references into temporaries: value() returns by value.
      const json left = e.value("left_behind", json::object());
      const json hints = e.value("left_behind_hint", json::object());
      const json unread = e.value("left_behind_unread", json::object());
      for (const auto& [module, found] : left.items()) {
        out << "      left behind (" << module << "): " << found.dump() << "\n";
        if (hints.contains(module)) out << "      " << as_text(hints[module]) << "\n";
      }
      for (const auto& [module, why] : unread.items()) {
        out << "      what " << module << " may have left behind could not be read: "
            << as_text(why) << "\n";
      }
    }
    for (const auto& s : st.value("steps", json::array())) {
      if (s.value("state", "") == "failed") {
        const auto detail = s.value("detail", json::object());
        out << "      step " << s.value("ordinal", 0) << " "
            << s.value("kind", "") << ": "
            << (detail.contains("error") ? as_text(detail["error"]) : std::string())
            << "\n";
      }
    }
    out << "      laswell.step in the target database has the statement and "
           "its result\n";
  }

  ToolContext& ctx_;
  DeployOptions opts_;
};

}  // namespace pglaswell
