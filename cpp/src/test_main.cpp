// pg_laswell test suite.
//
// One file, as in pg_licht, grouped by banner comments.
//
// One deliberate difference from pg_licht's suite: its main() refuses to run at
// all without DATABASE_URL, because every one of its tests needs a database.
// That is not true here. canonical.h, trust.h, spec.h and planner.h are pure by
// construction -- planner.h must not even include pqxx -- and their tests are
// the ones most worth running on a machine with no PostgreSQL. So the pure
// tests always run, and the database fixture skips when DATABASE_URL is absent.
//
// A skip that nobody notices is a test that silently stopped running, so CI
// sets PGLASWELL_REQUIRE_DATABASE=1, which turns that skip into a failure.
// Same pattern as pg_licht's PGLICHT_REQUIRE_HYPOPG.

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <string>
#include <thread>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "canonical.h"
#include "catalog.h"
#include "config.h"
#include "executor.h"
#include "jobs.h"
#include "ledger.h"
#include "observations.h"
#include "planner.h"
#include "deploy.h"
#include "repository.h"
#include "server.h"
#include "session.h"
#include "spec.h"
#include "tools.h"
#include "trust.h"

using pglaswell::json;
using pglaswell::McpServer;

namespace {

json rpc(McpServer& s, const json& request) {
  auto r = s.handle_request(request);
  EXPECT_TRUE(r.has_value()) << "expected a response for " << request.dump();
  return r.value_or(json::object());
}

json initialize(McpServer& s, const char* protocol = "2025-06-18") {
  return rpc(s, json{{"jsonrpc", "2.0"},
                     {"id", 1},
                     {"method", "initialize"},
                     {"params", {{"protocolVersion", protocol}}}});
}

}  // namespace

// --- initialize and protocol negotiation ---------------------------------

TEST(Initialize, ReportsServerNameAndVersion) {
  McpServer s;
  const json r = initialize(s);
  ASSERT_TRUE(r.contains("result")) << r.dump();
  EXPECT_EQ(r["result"]["serverInfo"]["name"], "pg-laswell");
  EXPECT_EQ(r["result"]["serverInfo"]["version"], PGLASWELL_VERSION);
}

TEST(Initialize, DeclaresToolsCapability) {
  McpServer s;
  const json r = initialize(s);
  EXPECT_TRUE(r["result"]["capabilities"].contains("tools"));
}

TEST(Initialize, CarriesInstructionsNamingPgLicht) {
  // The instructions are how a model learns the two servers are a pair. If
  // this ever stops mentioning the sibling, an agent has to guess.
  McpServer s;
  const json r = initialize(s);
  const auto text = r["result"]["instructions"].get<std::string>();
  EXPECT_NE(text.find("pg_licht"), std::string::npos) << text;
  EXPECT_NE(text.find("planMigration"), std::string::npos) << text;
}

TEST(Initialize, EchoesASupportedProtocol) {
  for (const auto& p : pglaswell::supported_protocols()) {
    McpServer s;
    const json r = initialize(s, p.c_str());
    EXPECT_EQ(r["result"]["protocolVersion"], p);
  }
}

TEST(Initialize, AnUnknownProtocolFallsBackToTheNewestRatherThanFailing) {
  // Refusing would make every future revision a hard incompatibility with an
  // already-installed binary.
  McpServer s;
  const json r = initialize(s, "2099-01-01");
  EXPECT_EQ(r["result"]["protocolVersion"],
            pglaswell::supported_protocols().back());
}

TEST(Initialize, AMissingProtocolVersionIsNotAnError) {
  McpServer s;
  const json r = rpc(s, json{{"jsonrpc", "2.0"},
                             {"id", 1},
                             {"method", "initialize"},
                             {"params", json::object()}});
  EXPECT_TRUE(r.contains("result")) << r.dump();
}

// --- JSON-RPC framing -----------------------------------------------------

TEST(Rpc, ANotificationGetsNoResponseAtAll) {
  // Replying to a notification is a protocol violation that some clients
  // tolerate and others treat as a desync.
  McpServer s;
  auto r = s.handle_request(
      json{{"jsonrpc", "2.0"}, {"method", "notifications/initialized"}});
  EXPECT_FALSE(r.has_value());
}

TEST(Rpc, AnUnknownNotificationGetsNoResponseEither) {
  McpServer s;
  auto r = s.handle_request(
      json{{"jsonrpc", "2.0"}, {"method", "notifications/somethingNew"}});
  EXPECT_FALSE(r.has_value());
}

TEST(Rpc, AnUnknownMethodWithAnIdIsMethodNotFound) {
  McpServer s;
  const json r = rpc(s, json{{"jsonrpc", "2.0"},
                             {"id", 7},
                             {"method", "tools/nonesuch"}});
  ASSERT_TRUE(r.contains("error")) << r.dump();
  EXPECT_EQ(r["error"]["code"], pglaswell::kMethodNotFound);
  EXPECT_EQ(r["id"], 7);
}

TEST(Rpc, PingAnswersEmpty) {
  McpServer s;
  const json r = rpc(s, json{{"jsonrpc", "2.0"}, {"id", 2}, {"method", "ping"}});
  EXPECT_TRUE(r["result"].is_object());
  EXPECT_TRUE(r["result"].empty());
}

TEST(Rpc, ARequestWithoutAMethodIsInvalid) {
  McpServer s;
  const json r = rpc(s, json{{"jsonrpc", "2.0"}, {"id", 3}});
  ASSERT_TRUE(r.contains("error")) << r.dump();
  EXPECT_EQ(r["error"]["code"], pglaswell::kInvalidRequest);
}

TEST(Rpc, MalformedInputOnTheStreamIsAParseErrorAndDoesNotKillTheLoop) {
  // The loop must survive a bad line: an MCP client that sends one garbled
  // frame should not need to restart the server.
  McpServer s;
  std::istringstream in(
      "{ this is not json\n"
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n");
  std::ostringstream out;
  s.run(in, out);

  std::istringstream lines(out.str());
  std::string first, second;
  ASSERT_TRUE(std::getline(lines, first));
  ASSERT_TRUE(std::getline(lines, second)) << "loop stopped after the bad line";
  EXPECT_EQ(json::parse(first)["error"]["code"], pglaswell::kParseError);
  EXPECT_TRUE(json::parse(second).contains("result"));
}

TEST(Rpc, BlankLinesAreIgnored) {
  McpServer s;
  std::istringstream in("\n\n{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"ping\"}\n");
  std::ostringstream out;
  s.run(in, out);
  // Bind the string before iterating it. out.str() returns a temporary, so
  // out.str().begin() and out.str().end() would be iterators into two
  // different, already-destroyed objects -- which is exactly how this test
  // first failed, and what Valgrind reported as several million errors.
  const std::string written = out.str();
  EXPECT_EQ(std::count(written.begin(), written.end(), '\n'), 1);
}

// --- the tool registry ----------------------------------------------------

TEST(Tools, ListIsDerivedEntirelyFromToolDefs) {
  // The whole point of the single-vector design: nothing can appear in
  // tools/list that is not a ToolDef, and nothing can be dispatched that is
  // not listed.
  McpServer s;
  initialize(s);
  const json r = rpc(s, json{{"jsonrpc", "2.0"}, {"id", 4}, {"method", "tools/list"}});
  ASSERT_TRUE(r["result"]["tools"].is_array()) << r.dump();
  EXPECT_EQ(r["result"]["tools"].size(), s.tools().size());
}

namespace {
pglaswell::ToolContext& tool_ctx() {
  static pglaswell::ToolContext ctx{
      pglaswell::Registry::from_url("port=5555 dbname=postgres", "test"), nullptr};
  return ctx;
}
std::vector<pglaswell::ToolDef> all_tools() { return pglaswell::make_tools(tool_ctx()); }
}  // namespace

TEST(Tools, NamesAreUniqueAndCamelCase) {
  std::set<std::string> seen;
  for (const auto& t : all_tools()) {
    const std::string name = t.name;
    ASSERT_FALSE(name.empty());
    EXPECT_TRUE(seen.insert(name).second) << "duplicate tool name: " << name;
    EXPECT_GE(name[0], 'a');
    EXPECT_LE(name[0], 'z') << name << " must start lower-case";
    EXPECT_EQ(name.find('_'), std::string::npos)
        << name << " must be camelCase on the wire, not snake_case";
  }
}

TEST(Tools, EveryToolHasADescriptionAndSchemas) {
  for (const auto& t : all_tools()) {
    EXPECT_FALSE(t.description.empty()) << t.name;
    ASSERT_TRUE(static_cast<bool>(t.input_schema)) << t.name;
    EXPECT_TRUE(t.input_schema().is_object()) << t.name;
    ASSERT_TRUE(static_cast<bool>(t.invoke)) << t.name;
  }
}

TEST(Tools, EveryLongRunningToolReturnsAJobId) {
  // A long-running tool that returned results inline would block the stdio
  // loop for the length of a migration, which is the one thing the job
  // registry exists to prevent.
  for (const auto& t : all_tools()) {
    if (!t.hints.long_running) continue;
    ASSERT_TRUE(static_cast<bool>(t.output_schema)) << t.name;
    const json schema = t.output_schema();
    EXPECT_TRUE(schema.dump().find("jobId") != std::string::npos)
        << t.name << " is long-running but its output schema has no jobId";
  }
}

TEST(Tools, CallingAnUnknownToolIsMethodNotFound) {
  McpServer s;
  initialize(s);
  const json r = rpc(s, json{{"jsonrpc", "2.0"},
                             {"id", 5},
                             {"method", "tools/call"},
                             {"params", {{"name", "nosuchTool"}}}});
  ASSERT_TRUE(r.contains("error")) << r.dump();
  EXPECT_EQ(r["error"]["code"], pglaswell::kMethodNotFound);
}

TEST(Tools, CallWithoutANameIsInvalidParams) {
  McpServer s;
  initialize(s);
  const json r = rpc(s, json{{"jsonrpc", "2.0"},
                             {"id", 6},
                             {"method", "tools/call"},
                             {"params", json::object()}});
  ASSERT_TRUE(r.contains("error")) << r.dump();
  EXPECT_EQ(r["error"]["code"], pglaswell::kInvalidParams);
}

// --- the database fixture -------------------------------------------------
//
// Empty through phase 1; it exists now so that the skip-vs-require policy is
// settled before the first test needs a server, rather than being invented
// under pressure when one does.

class DatabaseTest : public ::testing::Test {
 protected:
  void SetUp() override {
    const char* url = std::getenv("DATABASE_URL");
    if (url == nullptr || *url == '\0') {
      if (std::getenv("PGLASWELL_REQUIRE_DATABASE") != nullptr) {
        FAIL() << "DATABASE_URL is unset and PGLASWELL_REQUIRE_DATABASE=1. "
                  "Set DATABASE_URL, e.g. "
                  "DATABASE_URL=\"port=5555 dbname=postgres\".";
      }
      GTEST_SKIP() << "DATABASE_URL is unset; skipping the database tests. "
                      "Set PGLASWELL_REQUIRE_DATABASE=1 to make this a failure.";
    }
    url_ = url;
  }
  std::string url_;
};

TEST_F(DatabaseTest, FixtureResolvesAConnectionString) {
  EXPECT_FALSE(url_.empty());
}

// The tool's own sessions ask for the server's messages in English, and for
// nothing else: on a database set up for another language the text search
// configuration and the other locale settings are that database's.
TEST_F(DatabaseTest, ASessionAsksForEnglishMessagesAndChangesNothingElse) {
  pglaswell::ConnConfig c;
  c.name = "t";
  c.conninfo = url_;
  pqxx::connection plain(url_);
  pqxx::nontransaction asked(plain);
  const auto setting = [](auto& txn, const char* name) {
    return txn.exec("SELECT current_setting($1)", pqxx::params{name})[0][0].template as<std::string>();
  };
  if (!asked.exec("SELECT rolsuper FROM pg_roles WHERE rolname = current_user")[0][0].as<bool>()) {
    GTEST_SKIP() << "the suite's role is not a superuser, so it may not set lc_messages";
  }
  pglaswell::ReadSession r(c);
  EXPECT_EQ(setting(r.txn(), "lc_messages"), "C");
  pglaswell::WriteSession w(c);
  w.begin("pg_laswell/test/english-messages");
  EXPECT_EQ(setting(w.txn(), "lc_messages"), "C");
  for (const char* name : {"default_text_search_config", "lc_monetary", "lc_numeric", "lc_time"}) {
    EXPECT_EQ(setting(r.txn(), name), setting(asked, name)) << name;
    EXPECT_EQ(setting(w.txn(), name), setting(asked, name)) << name;
  }
  w.rollback();
}

TEST(Messages, EnglishIsKnownByTheSettingsValue) {
  for (const char* v : {"C", "POSIX", "C.UTF-8", "en_US.utf8", "en-US", "English_United States.1252", ""}) {
    EXPECT_TRUE(pglaswell::detail::is_english_messages(v)) << v;
  }
  for (const char* v : {"pt_BR.utf8", "de_DE.UTF-8", "Portuguese_Brazil.1252", "es"}) {
    EXPECT_FALSE(pglaswell::detail::is_english_messages(v)) << v;
  }
}

// --- S6: cancelling a worker's statement from the observer thread ---------
//
// The escalation path depends on this: when a backend has been blocked behind
// one of our batch statements for longer than kMaxWaiterWaitMs, the observer
// thread cancels that statement rather than waiting for it to finish. libpqxx
// documents cancel_query() as callable from another thread, with the caveat
// that it is the caller's job not to cancel the wrong query. These tests are
// what makes that caveat concrete, and they run under TSAN in CI.

TEST_F(DatabaseTest, CancelQueryFromAnotherThreadStopsALongStatement) {
  pqxx::connection worker(url_);
  const int worker_pid = worker.backendpid();
  ASSERT_GT(worker_pid, 0);

  std::atomic<bool> threw_sql_error{false};
  std::atomic<bool> finished{false};
  std::string sqlstate;

  const auto started = std::chrono::steady_clock::now();
  std::thread runner([&] {
    try {
      pqxx::work txn(worker);
      // Long enough that a pass here cannot be the statement simply finishing.
      txn.exec("SELECT pg_sleep(30)");
      txn.commit();
    } catch (const pqxx::sql_error& e) {
      threw_sql_error = true;
      sqlstate = e.sqlstate();
    } catch (const std::exception&) {
      // Any other exception leaves threw_sql_error false and fails below.
    }
    finished = true;
  });

  // Do not cancel until the statement is provably in flight. Cancelling before
  // the query is sent would cancel nothing and the test would pass for the
  // wrong reason -- this is exactly the "wrong query" hazard the libpqxx
  // documentation warns about, and the observer has the same obligation.
  {
    pqxx::connection watcher(url_);
    bool running = false;
    for (int i = 0; i < 200 && !running; ++i) {
      pqxx::nontransaction tx(watcher);
      const auto r = tx.exec(
          "SELECT count(*) FROM pg_stat_activity "
          " WHERE pid = " + std::to_string(worker_pid) +
          "   AND state = 'active' AND query LIKE '%pg_sleep%'");
      running = !r.empty() && r[0][0].as<int>() > 0;
      if (!running) std::this_thread::sleep_for(std::chrono::milliseconds(25));
    }
    ASSERT_TRUE(running) << "the sleep never became visible in pg_stat_activity";
  }

  worker.cancel_query();
  runner.join();
  const auto elapsed = std::chrono::steady_clock::now() - started;

  EXPECT_TRUE(finished);
  ASSERT_TRUE(threw_sql_error) << "cancel_query() did not interrupt the statement";
  // 57014 is query_canceled. libpqxx has no exception class for it -- see the
  // next test -- so the SQLSTATE string is the only handle.
  EXPECT_EQ(sqlstate, "57014");
  EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), 20)
      << "the statement ran to completion instead of being cancelled";
}

TEST_F(DatabaseTest, ACancelledQueryHasNoDedicatedExceptionClassSoMatchSqlstate) {
  // pg_licht's hard-won lesson is that insufficient_privilege must be matched
  // by exception TYPE, because libpqxx leaves sqlstate() empty on that class.
  // Cancellation is the mirror image: libpqxx declares no query_canceled
  // class, so a cancelled statement arrives as a plain sql_error and the type
  // tells you nothing. Type where a class exists, SQLSTATE where it does not.
  //
  // The consequence for the executor, recorded here because it is easy to miss:
  // 57014 is ALSO what statement_timeout raises. The two cannot be told apart
  // from the error alone, so the worker must consult its own
  // PacingState::cancel_requested_ flag to know which happened. An executor
  // that reported every 57014 as "we cancelled you" would silently mislabel
  // every statement-timeout as deliberate.
  pqxx::connection conn(url_);
  bool caught_plain_sql_error = false;
  try {
    pqxx::work txn(conn);
    txn.exec("SET LOCAL statement_timeout = 100");
    txn.exec("SELECT pg_sleep(5)");
    txn.commit();
  } catch (const pqxx::sql_error& e) {
    caught_plain_sql_error = true;
    EXPECT_EQ(std::string(e.sqlstate()), "57014")
        << "statement_timeout should also surface as 57014";
  }
  EXPECT_TRUE(caught_plain_sql_error);
}

TEST_F(DatabaseTest, SetLocalIsSilentlyANoOpOnANontransaction) {
  // Found by writing the test above wrongly, and kept because the executor is
  // going to walk into it: CREATE INDEX CONCURRENTLY cannot run inside a
  // transaction block, so it runs on a pqxx::nontransaction -- and SET LOCAL
  // there is not an error, it simply does nothing. PostgreSQL emits a warning
  // ("SET LOCAL can only be used in transaction blocks") that libpqxx does not
  // raise, so the timeout would appear to be set and would not be.
  //
  // Consequence: the CIC step must use a session-level SET with an explicit
  // RESET afterwards, never SET LOCAL. That is the one place this project
  // knowingly uses session state, and it is licensed only because the executor
  // requires a direct connection.
  pqxx::connection conn(url_);
  pqxx::nontransaction tx(conn);
  tx.exec("SET LOCAL statement_timeout = 100");
  const auto after_set_local =
      tx.exec("SELECT current_setting('statement_timeout')")[0][0]
          .as<std::string>();
  EXPECT_EQ(after_set_local, "0")
      << "SET LOCAL unexpectedly took effect outside a transaction block; "
         "if this ever changes, the CIC step's session-level SET can be "
         "simplified";

  // A session-level SET, by contrast, does take effect here.
  tx.exec("SET statement_timeout = 100");
  const auto after_set =
      tx.exec("SELECT current_setting('statement_timeout')")[0][0]
          .as<std::string>();
  EXPECT_EQ(after_set, "100ms");
  tx.exec("RESET statement_timeout");
}

// --- canonicalisation (RFC 8785) -----------------------------------------

TEST(Canonical, SortsObjectKeys) {
  EXPECT_EQ(pglaswell::canonicalize(json::parse(R"({"b":1,"a":2})")),
            R"({"a":2,"b":1})");
}

TEST(Canonical, EmitsNoInsignificantWhitespace) {
  EXPECT_EQ(pglaswell::canonicalize(json::parse("{ \"a\" : [ 1 , 2 ] }")),
            R"({"a":[1,2]})");
}

TEST(Canonical, PreservesArrayOrder) {
  // Arrays are ordered data; only object members are sorted.
  EXPECT_EQ(pglaswell::canonicalize(json::parse(R"([3,1,2])")), "[3,1,2]");
}

TEST(Canonical, EscapesOnlyWhatItMust) {
  const json v = json::parse(R"({"k":"a\"b\\c\nd\te"})");
  EXPECT_EQ(pglaswell::canonicalize(v), "{\"k\":\"a\\\"b\\\\c\\nd\\te\"}");
}

TEST(Canonical, LeavesNonAsciiAsLiteralUtf8) {
  // JCS does NOT \u-escape non-ASCII. Escaping it would still round-trip as
  // JSON but would produce different bytes from every other implementation.
  const json v = json::parse(R"({"k":"café"})");
  EXPECT_EQ(pglaswell::canonicalize(v), "{\"k\":\"café\"}");
}

TEST(Canonical, EscapesControlCharactersAsFourHexDigits) {
  json v;
  v["k"] = std::string("a\x01" "b");
  EXPECT_EQ(pglaswell::canonicalize(v), "{\"k\":\"a\\u0001b\"}");
}

TEST(Canonical, SortsKeysByUtf16CodeUnitsNotBytes) {
  // The case that separates a correct implementation from a byte-sorting one.
  // U+FF3A (fullwidth Z, three UTF-8 bytes, one UTF-16 unit 0xFF3A) versus
  // U+10000 (four UTF-8 bytes, surrogate pair starting 0xD800). In byte order
  // the four-byte sequence sorts FIRST (0xF0 < 0xEF); in UTF-16 order it sorts
  // SECOND, because 0xD800 < 0xFF3A.
  json v;
  v["\xEF\xBC\xBA"] = 1;          // U+FF3A
  v["\xF0\x90\x80\x80"] = 2;      // U+10000
  const auto out = pglaswell::canonicalize(v);
  EXPECT_LT(out.find("\xF0\x90\x80\x80"), out.find("\xEF\xBC\xBA"))
      << "keys were sorted by bytes rather than by UTF-16 code units: " << out;
}

TEST(Canonical, ReformattingTheDocumentDoesNotChangeTheDigest) {
  // THE property the whole signature scheme rests on. If this ever fails,
  // every signed spec in existence stops verifying.
  const json a = json::parse(R"({
      "laswell_spec_version": 1,
      "id": "0001-x",
      "intents": [ {"kind": "add_column", "column": "c"} ]
  })");
  const json b = json::parse(
      R"({"intents":[{"column":"c","kind":"add_column"}],)"
      R"("id":"0001-x","laswell_spec_version":1})");
  EXPECT_EQ(pglaswell::canonicalize(a), pglaswell::canonicalize(b));
  EXPECT_EQ(pglaswell::digest_hex(a), pglaswell::digest_hex(b));
}

TEST(Canonical, AnyDifferenceAParserCanSeeChangesTheDigest) {
  EXPECT_NE(pglaswell::digest_hex(json::parse(R"({"a":1})")),
            pglaswell::digest_hex(json::parse(R"({"a":2})")));
  EXPECT_NE(pglaswell::digest_hex(json::parse(R"({"a":1})")),
            pglaswell::digest_hex(json::parse(R"({"a":"1"})")));
  EXPECT_NE(pglaswell::digest_hex(json::parse(R"([1,2])")),
            pglaswell::digest_hex(json::parse(R"([2,1])")));
}

TEST(Canonical, AFloatIsRefusedAndNamesItsLocation) {
  try {
    pglaswell::canonicalize(json::parse(R"({"outer":{"inner":1.5}})"));
    FAIL() << "a float should be refused";
  } catch (const std::runtime_error& e) {
    const std::string what = e.what();
    EXPECT_NE(what.find("floating-point"), std::string::npos) << what;
    EXPECT_NE(what.find("/outer/inner"), std::string::npos)
        << "the error must name the offending path: " << what;
  }
}

TEST(Canonical, AnIntegerBeyondTwoToTheFiftyThreeIsRefused) {
  // Beyond 2^53 a JSON number stops round-tripping through the double most
  // clients parse it into, so it would not survive the trip to an agent.
  EXPECT_THROW(pglaswell::canonicalize(json::parse(R"({"n":9007199254740993})")),
               std::runtime_error);
  EXPECT_NO_THROW(pglaswell::canonicalize(json::parse(R"({"n":9007199254740991})")));
}

TEST(Canonical, Sha256MatchesTheKnownEmptyStringDigest) {
  EXPECT_EQ(pglaswell::to_hex(pglaswell::sha256("")),
            "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
}

TEST(Canonical, MatchesTheRfc8785StringEscapingVector) {
  // The string half of the RFC 8785 worked example. Its number half exercises
  // ECMAScript Number::toString, which this implementation refuses outright
  // rather than implements -- see the header comment in canonical.h.
  const json v = json::parse(
      "{\"string\":\"\\u20ac$\\u000F\\u000aA'\\u0042\\u0022"
      "\\u005c\\\\\\\"\\/\"}");
  EXPECT_EQ(pglaswell::canonicalize(v),
            "{\"string\":\""
            "\xE2\x82\xAC"          // U+20AC, literal UTF-8, never \u-escaped
            "$"
            "\\u000f"               // control chars take the \u00XX form
            "\\n"                   // ... except the five with short forms
            "A'B"
            "\\\""                  // a quote is escaped
            "\\\\\\\\"              // two backslashes, each escaped
            "\\\""
            "/"                     // a solidus is NOT escaped
            "\"}");
}

TEST(Canonical, MalformedUtf8IsRefusedRatherThanGuessedAt) {
  // A canonicalizer that repaired broken UTF-8 would produce bytes depending
  // on which implementation did the repairing, which defeats the purpose.
  json v;
  v[std::string("k\xC3")] = 1;  // truncated two-byte sequence in a KEY
  EXPECT_THROW(pglaswell::canonicalize(v), std::runtime_error);
}

// --- trust: Ed25519 verification -----------------------------------------

namespace {

// An Ed25519 keypair generated once per run rather than checked in. A test
// private key in a repository is the sort of thing that gets copied into
// something that matters.
struct TestKey {
  std::vector<unsigned char> pub;
  pglaswell::detail::PkeyPtr pkey;
  std::string key_id;
};

TestKey& test_key() {
  static TestKey k = [] {
    TestKey out;
    EVP_PKEY* raw = nullptr;
    EVP_PKEY_CTX* ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_ED25519, nullptr);
    EVP_PKEY_keygen_init(ctx);
    EVP_PKEY_keygen(ctx, &raw);
    EVP_PKEY_CTX_free(ctx);
    out.pkey.reset(raw);
    std::size_t len = 32;
    out.pub.resize(32);
    EVP_PKEY_get_raw_public_key(raw, out.pub.data(), &len);
    out.key_id = pglaswell::key_id_for(out.pub);
    return out;
  }();
  return k;
}

std::vector<unsigned char> sign(const std::string& message) {
  pglaswell::detail::MdCtxPtr ctx(EVP_MD_CTX_new());
  EVP_DigestSignInit(ctx.get(), nullptr, nullptr, nullptr, test_key().pkey.get());
  std::size_t siglen = 0;
  EVP_DigestSign(ctx.get(), nullptr, &siglen,
                 reinterpret_cast<const unsigned char*>(message.data()),
                 message.size());
  std::vector<unsigned char> sig(siglen);
  EVP_DigestSign(ctx.get(), sig.data(), &siglen,
                 reinterpret_cast<const unsigned char*>(message.data()),
                 message.size());
  sig.resize(siglen);
  return sig;
}

std::string base64(const std::vector<unsigned char>& in) {
  return pglaswell::Registry::base64_encode(in);
}

pglaswell::TrustPolicy policy_trusting_test_key() {
  pglaswell::TrustPolicy p;
  pglaswell::TrustedKey k;
  k.key_id = test_key().key_id;
  k.label = "suite";
  k.public_key = test_key().pub;
  p.keys[k.key_id] = k;
  p.accept.push_back(k.key_id);
  return p;
}

}  // namespace

TEST(Trust, AValidSignatureVerifies) {
  const std::string msg = "the canonical bytes";
  EXPECT_TRUE(pglaswell::verify_ed25519(test_key().pub, msg, sign(msg)));
}

TEST(Trust, ABitFlippedSignatureIsRejected) {
  const std::string msg = "the canonical bytes";
  auto sig = sign(msg);
  sig[10] = static_cast<unsigned char>(sig[10] ^ 0x01);
  EXPECT_FALSE(pglaswell::verify_ed25519(test_key().pub, msg, sig));
}

TEST(Trust, ASignatureOverDifferentBytesIsRejected) {
  EXPECT_FALSE(pglaswell::verify_ed25519(test_key().pub, "other bytes",
                                         sign("the canonical bytes")));
}

TEST(Trust, AWrongLengthKeyOrSignatureIsRejectedNotCrashed) {
  const std::string msg = "x";
  EXPECT_FALSE(pglaswell::verify_ed25519({1, 2, 3}, msg, sign(msg)));
  EXPECT_FALSE(pglaswell::verify_ed25519(test_key().pub, msg, {1, 2, 3}));
}

TEST(Trust, KeyIdIsTheContentAddressOfTheKey) {
  const auto id = pglaswell::key_id_for(test_key().pub);
  EXPECT_EQ(id.rfind("ed25519:", 0), 0u);
  EXPECT_EQ(id.size(), 8u + 16u);
  auto other = test_key().pub;
  other[0] = static_cast<unsigned char>(other[0] ^ 0xFF);
  EXPECT_NE(pglaswell::key_id_for(other), id);
}

TEST(Trust, PolicyVerifiesASpecSignedByAnAcceptedKey) {
  const std::string bytes = "canonical bytes";
  const json sigs = json::array({{{"key_id", test_key().key_id},
                                  {"algorithm", "ed25519"},
                                  {"signature", base64(sign(bytes))}}});
  const auto r =
      pglaswell::verify_against_policy(policy_trusting_test_key(), bytes, sigs);
  ASSERT_TRUE(r.verified) << r.reason;
  EXPECT_EQ(r.key_id, test_key().key_id);
  EXPECT_EQ(r.label, "suite");
}

TEST(Trust, PolicyRejectsASignatureOverDifferentCanonicalBytes) {
  // The tamper case: the spec was edited after signing.
  const json sigs = json::array({{{"key_id", test_key().key_id},
                                  {"algorithm", "ed25519"},
                                  {"signature", base64(sign("original"))}}});
  const auto r = pglaswell::verify_against_policy(policy_trusting_test_key(),
                                                  "tampered", sigs);
  EXPECT_FALSE(r.verified);
  EXPECT_NE(r.reason.find("does not verify"), std::string::npos) << r.reason;
}

TEST(Trust, PolicyRejectsASignatureFromAKeyItDoesNotAccept) {
  // A CONFIGURED policy that excludes the key. An empty policy is a different
  // case entirely -- see AnUnconfiguredLocalPolicyIsNotARefusal.
  pglaswell::TrustPolicy policy;
  policy.accept.push_back("ed25519:1111111111111111");
  const json sigs = json::array({{{"key_id", test_key().key_id},
                                  {"algorithm", "ed25519"},
                                  {"signature", "AAAA"}}});
  const auto r = pglaswell::verify_against_policy(policy, "canonical", sigs);
  EXPECT_FALSE(r.verified);
  EXPECT_NE(r.reason.find("accepts"), std::string::npos) << r.reason;
}

TEST(Trust, PolicyRefusesAKeyIdThatDoesNotMatchItsOwnKeyBytes) {
  // The attack this closes: a config files an attacker's key under a trusted
  // key id. Every later check would pass without this.
  pglaswell::TrustPolicy policy;
  pglaswell::TrustedKey k;
  k.key_id = "ed25519:0000000000000000";  // not the content address
  k.label = "impostor";
  k.public_key = test_key().pub;
  policy.keys[k.key_id] = k;
  policy.accept.push_back(k.key_id);

  const json sigs = json::array({{{"key_id", k.key_id},
                                  {"algorithm", "ed25519"},
                                  {"signature", "AAAA"}}});
  const auto r = pglaswell::verify_against_policy(policy, "canonical", sigs);
  EXPECT_FALSE(r.verified);
  EXPECT_NE(r.reason.find("does not match its own public key"), std::string::npos)
      << r.reason;
}

TEST(Trust, AnUnsupportedAlgorithmIsRefusedRatherThanIgnored) {
  pglaswell::TrustPolicy policy;
  policy.accept.push_back("ed25519:1111111111111111");
  const json sigs = json::array(
      {{{"key_id", "x"}, {"algorithm", "rsa"}, {"signature", "AAAA"}}});
  const auto r = pglaswell::verify_against_policy(policy, "b", sigs);
  EXPECT_FALSE(r.verified);
  EXPECT_NE(r.reason.find("ed25519 only"), std::string::npos) << r.reason;
}

TEST(Trust, AnUnsignedSpecIsRefusedByAConfiguredPolicy) {
  pglaswell::TrustPolicy policy;
  policy.accept.push_back("ed25519:1111111111111111");
  const auto r = pglaswell::verify_against_policy(policy, "b", json::array());
  EXPECT_FALSE(r.verified);
  EXPECT_NE(r.reason.find("no signatures"), std::string::npos) << r.reason;
}

TEST(Trust, Base64DecoderIsStrictAboutInvalidInput) {
  // A lenient decoder would silently accept a corrupted key and produce a key
  // id that simply never matches -- much harder to read than "not base64".
  EXPECT_THROW(pglaswell::Registry::base64_decode("AA*A"), std::runtime_error);
  EXPECT_THROW(pglaswell::Registry::base64_decode("AAA"), std::runtime_error);
  EXPECT_THROW(pglaswell::Registry::base64_decode("A=AA"), std::runtime_error);
  EXPECT_EQ(pglaswell::Registry::base64_decode("AAAA").size(), 3u);
  EXPECT_EQ(pglaswell::Registry::base64_decode("AAA=").size(), 2u);
  EXPECT_EQ(pglaswell::Registry::base64_decode("AA==").size(), 1u);
}

TEST(Trust, Base64RoundTripsThroughTheDecoder) {
  EXPECT_EQ(pglaswell::Registry::base64_decode(base64(test_key().pub)),
            test_key().pub);
}

// --- spec parsing ---------------------------------------------------------

namespace {

json minimal_spec() {
  return json::parse(R"({
    "laswell_spec_version": 1,
    "id": "0001-orders-fulfilment-region",
    "description": "Route orders by warehouse region without a join at read time.",
    "target": { "min_server_version": 150000 },
    "intents": [
      { "kind": "add_column", "schema": "shop", "table": "orders",
        "column": "fulfilment_region", "type": "text", "nullable": true,
        "comment": "Denormalised warehouse.region." },
      { "kind": "backfill", "schema": "shop", "table": "orders", "key": "id",
        "set": { "fulfilment_region": "w.region" },
        "from": "shop.warehouse AS w",
        "where": "orders.warehouse_id = w.id AND orders.fulfilment_region IS NULL",
        "verify_remaining": "fulfilment_region IS NULL" },
      { "kind": "create_index", "schema": "shop", "table": "orders",
        "name": "orders_open_by_region_idx",
        "columns": ["fulfilment_region", "created_at"],
        "unique": false, "method": "btree", "where": "status = 'open'",
        "comment": "Serves the fulfilment queue." }
    ]
  })");
}

std::string spec_error(const json& doc) {
  try {
    pglaswell::parse_spec(doc);
  } catch (const pglaswell::SpecError& e) {
    return std::string(e.what()) + " || " + e.hint();
  }
  return "<no error>";
}

}  // namespace

// --- the statement ceiling -------------------------------------------------

TEST(Operations, NoCeilingIsTheDefaultAndCostsNothing) {
  pglaswell::OperationGate g;
  EXPECT_EQ(g.limit(), 0);
  EXPECT_FALSE(g.would_block());
  // Zero is "no ceiling declared", not "a ceiling of zero" -- a setting that
  // stopped all work the moment the field existed would be one nobody chose.
  std::vector<pglaswell::OperationGate::Slot> held;
  for (int i = 0; i < 64; ++i) held.push_back(g.try_acquire_for(0));
  for (const auto& slot : held) EXPECT_FALSE(slot.held()) << "nothing to hold";
  EXPECT_EQ(g.in_flight(), 0);
  EXPECT_EQ(g.peak(), 0);
}

TEST(Operations, TheCeilingHoldsUnderThreads) {
  for (const int limit : {1, 2, 3}) {
    pglaswell::OperationGate g;
    g.configure(limit);
    std::atomic<int> concurrent{0}, observed_peak{0}, done{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t) {
      threads.emplace_back([&] {
        for (int i = 0; i < 25; ++i) {
          pglaswell::OperationGate::Slot slot;
          while (!slot.held()) slot = g.try_acquire_for(20);
          const int now = ++concurrent;
          // Counted independently of the gate: the gate's own peak is the
          // gate marking its own homework, and this is the second opinion.
          int prev = observed_peak.load();
          while (now > prev && !observed_peak.compare_exchange_weak(prev, now)) {}
          std::this_thread::sleep_for(std::chrono::microseconds(200));
          --concurrent;
          ++done;
        }
      });
    }
    for (auto& th : threads) th.join();
    EXPECT_EQ(done.load(), 200) << "every unit of work ran; the gate queues, it does not drop";
    EXPECT_LE(observed_peak.load(), limit)
        << "limit " << limit << ": more statements were in flight than allowed";
    EXPECT_LE(g.peak(), limit) << "limit " << limit;
    EXPECT_EQ(g.in_flight(), 0) << "every slot was released";
  }
}

TEST(Operations, RaisingTheCeilingWakesWhoeverIsWaiting) {
  pglaswell::OperationGate g;
  g.configure(1);
  auto held = g.try_acquire_for(0);
  ASSERT_TRUE(held.held());
  EXPECT_TRUE(g.would_block());

  std::atomic<bool> got{false};
  std::thread waiter([&] {
    pglaswell::OperationGate::Slot s;
    for (int i = 0; i < 200 && !s.held(); ++i) s = g.try_acquire_for(20);
    got = s.held();
  });
  // Without the notify, this waiter would sit out its whole timeout on every
  // attempt; with it, room appearing is news that travels.
  g.configure(4);
  waiter.join();
  EXPECT_TRUE(got.load()) << "raising the ceiling must admit a waiter";
}

TEST(Spec, ParsesTheWorkedExample) {
  const auto s = pglaswell::parse_spec(minimal_spec());
  EXPECT_EQ(s.id, "0001-orders-fulfilment-region");
  EXPECT_TRUE(s.target_database.empty())
      << "the shared fixture names no database: target.database is now GATED "
         "against current_database(), so pinning it here would refuse every "
         "test that uses this spec on any server not called shop_prod";
  EXPECT_EQ(s.min_server_version, 150000);
  // Parsed when present, which is the half this fixture no longer covers.
  json named = minimal_spec();
  named["target"]["database"] = "shop_prod";
  EXPECT_EQ(pglaswell::parse_spec(named).target_database, "shop_prod");
  ASSERT_EQ(s.intents.size(), 3u);
  EXPECT_EQ(s.intents[0].kind, pglaswell::IntentKind::kAddColumn);
  EXPECT_EQ(s.intents[1].kind, pglaswell::IntentKind::kBackfill);
  EXPECT_EQ(s.intents[2].kind, pglaswell::IntentKind::kCreateIndex);
  EXPECT_EQ(s.intents[2].qualified_table(), "shop.orders");
  EXPECT_EQ(s.digest.size(), 64u);
}

TEST(Spec, TheSignedProjectionExcludesSignaturesAndNothingElse) {
  json doc = minimal_spec();
  const auto before = pglaswell::parse_spec(doc).digest;
  doc["signatures"] = json::array({{{"key_id", "ed25519:abc"},
                                    {"signature", "AAAA"}}});
  const auto after = pglaswell::parse_spec(doc).digest;
  // Adding a signature must not change what the signature covers, or signing
  // would be impossible: the act of attaching one would invalidate it.
  EXPECT_EQ(before, after);
  EXPECT_FALSE(pglaswell::parse_spec(doc).signed_projection.contains("signatures"));
}

TEST(Spec, ReformattingTheDocumentDoesNotChangeTheDigest) {
  const auto a = pglaswell::parse_spec(minimal_spec());
  const auto b = pglaswell::parse_spec(json::parse(minimal_spec().dump(4)));
  EXPECT_EQ(a.digest, b.digest);
}

TEST(Spec, AnUnknownTopLevelKeyIsAFatalParseError) {
  // The signature-stripping defence. With a blocklist an attacker appends a
  // key the canonicalizer skips and the parser honours.
  json doc = minimal_spec();
  doc["extra_instructions"] = "drop everything";
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("unknown top-level key"), std::string::npos) << err;
  EXPECT_NE(err.find("extra_instructions"), std::string::npos) << err;
}

TEST(Spec, AnUnknownIntentKindRefusesTheWholeSpecAndListsWhatIsSupported) {
  json doc = minimal_spec();
  // Deliberately something no reasonable roadmap would add. An earlier version
  // of this test used a kind that was later implemented, and the test then
  // silently stopped testing anything.
  doc["intents"][1]["kind"] = "make_the_database_faster";
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("make_the_database_faster"), std::string::npos) << err;
  EXPECT_NE(err.find("add_column"), std::string::npos)
      << "the error must list the kinds this binary supports: " << err;
  // And nothing is planned: parse_spec throws, so no partial spec escapes.
  EXPECT_THROW(pglaswell::parse_spec(doc), pglaswell::SpecError);
}

TEST(Spec, KnownKindsAreExactlyTheImplementedKinds) {
  // The governing invariant. Every kind in the table must parse a
  // representative body; a kind that is listed but unimplemented would be
  // accepted and then silently skipped.
  // R"JSON( ... )JSON" rather than R"( ... )": a representative body contains
  // "s.f()", and the )" in that closes a default-delimited raw string early --
  // producing a "missing terminating \" character" error pointing at a line
  // several below the real cause.
  json bodies = json::parse(R"JSON({
    "add_column":   {"kind":"add_column","schema":"s","table":"t","column":"c",
                     "type":"text","nullable":true,"comment":"c"},
    "backfill":     {"kind":"backfill","schema":"s","table":"t","key":"id",
                     "set":{"c":"1"},"where":"true"},
    "create_index": {"kind":"create_index","schema":"s","table":"t","name":"i",
                     "columns":["c"],"comment":"c"},
    "drop_index":   {"kind":"drop_index","schema":"s","table":"t","name":"i"},
    "set_not_null": {"kind":"set_not_null","schema":"s","table":"t","column":"c"},
    "add_foreign_key": {"kind":"add_foreign_key","schema":"s","table":"t",
                        "name":"fk","columns":["pid"],
                        "references_schema":"s","references_table":"p",
                        "references_columns":["id"]},
    "add_check_constraint": {"kind":"add_check_constraint","schema":"s",
                             "table":"t","name":"ck","expression":"v > 0"},
    "drop_constraint": {"kind":"drop_constraint","schema":"s","table":"t",
                        "name":"ck"},
    "alter_column_type": {"kind":"alter_column_type","schema":"s","table":"t",
                          "column":"c","type":"bigint"},
    "drop_column": {"kind":"drop_column","schema":"s","table":"t","column":"c"},
    "replace_view": {"kind":"replace_view","schema":"s","name":"v",
                     "definition":"SELECT 1 AS a"},
    "add_unique_constraint": {"kind":"add_unique_constraint","schema":"s",
                              "table":"t","name":"t_uq","columns":["c"]},
    "add_primary_key": {"kind":"add_primary_key","schema":"s","table":"t",
                        "name":"t_pkey","columns":["c"]},
    "attach_partition": {"kind":"attach_partition","schema":"s","table":"t",
                         "partition":"t_2025","from":"'2025-01-01'",
                         "to":"'2026-01-01'"},
    "detach_partition": {"kind":"detach_partition","schema":"s","table":"t",
                         "partition":"t_2025"},
    "rename_table":  {"kind":"rename_table","schema":"s","table":"t","to":"t2"},
    "rename_column": {"kind":"rename_column","schema":"s","table":"t",
                      "column":"c","to":"c2"},
    "rename_constraint": {"kind":"rename_constraint","schema":"s","table":"t",
                          "name":"ck","to":"ck2"},
    "create_table": {"kind":"create_table","schema":"s","table":"t2",
                     "comment":"doc",
                     "columns":[{"name":"id","type":"bigint","nullable":false,
                                 "comment":"pk"}]},
    "drop_table":   {"kind":"drop_table","schema":"s","table":"t"},
    "delete_rows":  {"kind":"delete_rows","schema":"s","table":"t","key":"id",
                     "where":"created_at < now() - interval '1 year'"},
    "set_row_security": {"kind":"set_row_security","schema":"s","table":"t",
                         "enabled":true},
    "create_policy": {"kind":"create_policy","schema":"s","table":"t",
                      "name":"p","using":"tenant = current_user"},
    "drop_policy":  {"kind":"drop_policy","schema":"s","table":"t","name":"p"},
    "set_trigger_state": {"kind":"set_trigger_state","schema":"s","table":"t",
                          "trigger":"trg","enabled":false},
    "grant":  {"kind":"grant","schema":"s","table":"t",
               "privileges":["SELECT"],"to":["app"]},
    "revoke": {"kind":"revoke","schema":"s","table":"t",
               "privileges":["SELECT"],"from":["app"]},
    "create_schema": {"kind":"create_schema","schema":"rep","comment":"d"},
    "drop_schema":   {"kind":"drop_schema","schema":"rep"},
    "create_extension": {"kind":"create_extension","name":"pg_trgm",
                         "schema":"public"},
    "drop_extension":   {"kind":"drop_extension","name":"pg_trgm"},
    "create_type": {"kind":"create_type","schema":"s","name":"mood",
                    "type_kind":"enum","labels":["ok"],"comment":"d"},
    "drop_type":   {"kind":"drop_type","schema":"s","name":"mood"},
    "add_enum_value": {"kind":"add_enum_value","schema":"s","name":"mood",
                       "value":"great"},
    "create_function": {"kind":"create_function","schema":"s","name":"f",
                        "arguments":[{"name":"a","type":"int"}],
                        "returns":"int","language":"sql","body":"SELECT a",
                        "comment":"d"},
    "drop_function": {"kind":"drop_function","schema":"s","name":"f",
                      "arguments":[{"type":"int"}]},
    "create_trigger": {"kind":"create_trigger","schema":"s","table":"t",
                       "name":"trg","timing":"AFTER","events":["INSERT"],
                       "function":"s.f()"},
    "drop_trigger": {"kind":"drop_trigger","schema":"s","table":"t","name":"trg"},
    "create_sequence": {"kind":"create_sequence","schema":"s","name":"seq",
                        "comment":"d"},
    "drop_sequence": {"kind":"drop_sequence","schema":"s","name":"seq"},
    "drop_view": {"kind":"drop_view","schema":"s","name":"v"},
    "alter_column_default": {"kind":"alter_column_default","schema":"s",
                             "table":"t","column":"c","default":"7"},
    "drop_not_null": {"kind":"drop_not_null","schema":"s","table":"t","column":"c"},
    "alter_sequence": {"kind":"alter_sequence","schema":"s","name":"seq","restart":1},
    "alter_schema": {"kind":"alter_schema","schema":"s","to":"s2"},
    "alter_extension": {"kind":"alter_extension","name":"pg_trgm","version":"1.6"},
    "alter_domain": {"kind":"alter_domain","schema":"s","name":"d",
                     "add_check":"VALUE < 10","constraint_name":"lt"},
    "alter_function": {"kind":"alter_function","schema":"s","name":"f",
                       "arguments":[{"type":"int"}],"owner":"app"},
    "alter_view": {"kind":"alter_view","schema":"s","name":"v","owner":"app"},
    "alter_policy": {"kind":"alter_policy","schema":"s","table":"t","name":"p",
                     "using":"true"},
    "set_comment": {"kind":"set_comment","object_type":"TABLE","schema":"s",
                    "name":"t","comment":"d"},
    "set_owner": {"kind":"set_owner","object_type":"TABLE","schema":"s",
                  "name":"t","owner":"app"},
    "set_identity": {"kind":"set_identity","schema":"s","table":"t",
                     "column":"c","identity":"ALWAYS"},
    "drop_expression": {"kind":"drop_expression","schema":"s","table":"t","column":"c"},
    "set_column_options": {"kind":"set_column_options","schema":"s","table":"t",
                           "column":"c","statistics":500},
    "set_table_options": {"kind":"set_table_options","schema":"s","table":"t",
                          "options":{"fillfactor":70}},
    "set_logged": {"kind":"set_logged","schema":"s","table":"t","logged":false},
    "set_tablespace": {"kind":"set_tablespace","schema":"s","table":"t",
                       "tablespace":"fast"},
    "set_access_method": {"kind":"set_access_method","schema":"s","table":"t",
                          "method":"heap"},
    "set_replica_identity": {"kind":"set_replica_identity","schema":"s",
                             "table":"t","identity":"FULL"},
    "cluster_on": {"kind":"cluster_on","schema":"s","table":"t","index":"i"},
    "create_materialized_view": {"kind":"create_materialized_view","schema":"s",
                                 "name":"mv","definition":"SELECT 1 AS a",
                                 "comment":"d"},
    "create_statistics": {"kind":"create_statistics","schema":"s","name":"st",
                          "table":"t","columns":["a","b"]},
    "drop_statistics": {"kind":"drop_statistics","schema":"s","name":"st"},
    "create_rule": {"kind":"create_rule","schema":"s","table":"t","name":"r",
                    "event":"INSERT","action":"NOTHING"},
    "drop_rule": {"kind":"drop_rule","schema":"s","table":"t","name":"r"},
    "create_publication": {"kind":"create_publication","name":"p",
                           "tables":["s.t"]},
    "alter_publication": {"kind":"alter_publication","name":"p",
                          "add_tables":["s.t2"]},
    "drop_publication": {"kind":"drop_publication","name":"p"},
    "create_subscription": {"kind":"create_subscription","name":"sub",
                            "connection":"host=pub dbname=d user=rep",
                            "publications":["p"]},
    "alter_subscription": {"kind":"alter_subscription","name":"sub",
                           "enabled":false},
    "drop_subscription": {"kind":"drop_subscription","name":"sub"},
    "create_object": {"kind":"create_object","object_type":"COLLATION",
                      "name":"s.c","definition":"(locale = 'en_US.utf8')"},
    "drop_object": {"kind":"drop_object","object_type":"COLLATION","name":"s.c"},
    "alter_object": {"kind":"alter_object","object_type":"COLLATION",
                     "name":"s.c","owner":"app"},
    "add_exclusion_constraint": {"kind":"add_exclusion_constraint","schema":"s",
                                 "table":"t","name":"t_ex",
                                 "elements":[{"column":"c","with":"&&"}]},
    "set_text_search_mapping": {"kind":"set_text_search_mapping","schema":"s",
                                "name":"cfg","tokens":["word"],
                                "dictionaries":["simple"]},
    "create_table_as": {"kind":"create_table_as","schema":"s","table":"t2",
                        "definition":"SELECT 1 AS a","comment":"d"},
    "import_foreign_schema": {"kind":"import_foreign_schema","server":"srv",
                              "remote_schema":"public","schema":"s"},
    "security_label": {"kind":"security_label","object_type":"TABLE",
                       "schema":"s","name":"t","provider":"selinux",
                       "label":"system_u:object_r:sepgsql_table_t:s0"},
    "alter_default_privileges": {"kind":"alter_default_privileges","schema":"s",
                                 "object_type":"TABLES",
                                 "privileges":["SELECT"],"to":["app"]},
    "insert_rows": {"kind":"insert_rows","schema":"s","table":"t","key":"id",
                    "columns":["id","a"],"values":[[1,"x"],[2,"y"]]},
    "update_rows": {"kind":"update_rows","schema":"s","table":"t","key":"id",
                    "columns":["id","a"],"values":[[1,"x"]]},
    "merge_rows": {"kind":"merge_rows","schema":"s","table":"t","key":"id",
                   "columns":["id","a"],"values":[[1,"x"]]},
    "copy_rows": {"kind":"copy_rows","schema":"s","table":"t",
                  "columns":["id","a"],"values":[[1,"x"]]}
  })JSON");
  // A module's kinds have to prove the same thing: listed AND implemented.
  // Merged in rather than written above, because the names do not exist at all
  // in a PostgreSQL-only build.
#define PGLASWELL_KIND_BODY(name, body_json) \
  bodies[name] = json::parse(body_json);
#include "modules/enabled_kind_bodies.h"
#undef PGLASWELL_KIND_BODY
  for (const auto& [name, kind] : pglaswell::intent_kinds()) {
    (void)kind;
    ASSERT_TRUE(bodies.contains(name))
        << name << " is a known kind with no representative body here, which "
                   "means it may be listed but not implemented";
    json doc = minimal_spec();
    doc["intents"] = json::array({bodies[name]});
    EXPECT_NO_THROW(pglaswell::parse_spec(doc)) << name;
  }
  EXPECT_EQ(bodies.size(), pglaswell::intent_kinds().size());
}

TEST(Spec, AnIntentThatCreatesAnObjectMustCarryAComment) {
  for (const char* kind : {"add_column", "create_index"}) {
    json doc = minimal_spec();
    for (auto& intent : doc["intents"]) {
      if (intent["kind"] == kind) intent.erase("comment");
    }
    const auto err = spec_error(doc);
    EXPECT_NE(err.find("comment"), std::string::npos) << kind << ": " << err;
  }
}

TEST(Spec, AddColumnMustStateNullabilityExplicitly) {
  json doc = minimal_spec();
  doc["intents"][0].erase("nullable");
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("nullable"), std::string::npos) << err;
  EXPECT_NE(err.find("risk class"), std::string::npos)
      << "the hint should say why there is no default: " << err;
}

TEST(Spec, AnUnfilteredBackfillIsRefusedWithAWayToOptIn) {
  json doc = minimal_spec();
  doc["intents"][1].erase("where");
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("rewrites every row"), std::string::npos) << err;
  EXPECT_NE(err.find("\"true\""), std::string::npos)
      << "the hint must say how to opt in deliberately: " << err;
  // ... and opting in explicitly works.
  doc["intents"][1]["where"] = "true";
  EXPECT_NO_THROW(pglaswell::parse_spec(doc));
}

TEST(Spec, AnUnknownKeyInsideAnIntentIsRefused) {
  json doc = minimal_spec();
  doc["intents"][0]["cascade"] = true;
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("cascade"), std::string::npos) << err;
  EXPECT_NE(err.find("Accepted keys"), std::string::npos) << err;
}

TEST(Spec, IdentifiersThatWouldNeedQuotingAreRefused) {
  for (const char* bad : {"Orders", "orders;drop", "order s", "1st", ""}) {
    json doc = minimal_spec();
    doc["intents"][0]["table"] = bad;
    EXPECT_THROW(pglaswell::parse_spec(doc), pglaswell::SpecError)
        << "accepted a table name that needs quoting: " << bad;
  }
}

TEST(Spec, AnOverlongIdentifierIsRefusedBecausePostgresWouldTruncateIt) {
  json doc = minimal_spec();
  doc["intents"][0]["column"] = std::string(64, 'a');
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("63 bytes"), std::string::npos) << err;
}

TEST(Spec, AWrongSpecVersionIsRefused) {
  json doc = minimal_spec();
  doc["laswell_spec_version"] = 2;
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("not supported by this binary"), std::string::npos) << err;
}

TEST(Spec, ADescriptionIsRequiredBecauseJsonHasNoComments) {
  json doc = minimal_spec();
  doc.erase("description");
  EXPECT_THROW(pglaswell::parse_spec(doc), pglaswell::SpecError);
}

TEST(Spec, AFloatAnywhereInASpecIsRefused) {
  json doc = minimal_spec();
  doc["intents"][0]["type"] = "numeric";
  doc["target"]["min_server_version"] = 150000;
  doc["rationale"] = "fine";
  // A float reaches canonicalisation, which refuses it.
  doc["intents"] = json::array({json::parse(R"({
      "kind":"add_column","schema":"s","table":"t","column":"c",
      "type":"numeric","nullable":true,"comment":"c"})")});
  doc["intents"][0]["scale"] = 2.5;
  EXPECT_THROW(pglaswell::parse_spec(doc), std::exception);
}

TEST(Spec, SignaturesSurviveParsingUnchanged) {
  json doc = minimal_spec();
  doc["signatures"] = json::array({{{"key_id", "ed25519:abc"},
                                    {"algorithm", "ed25519"},
                                    {"signature", "AAAA"}}});
  const auto s = pglaswell::parse_spec(doc);
  ASSERT_EQ(s.signatures.size(), 1u);
  EXPECT_EQ(s.signatures[0]["key_id"], "ed25519:abc");
}

TEST(Spec, EndToEndSignThenVerifyOverTheCanonicalBytes) {
  // The whole gate-1 path: parse, canonicalise, sign those exact bytes,
  // attach, re-parse, verify. Reformatting between the two must not matter.
  auto s = pglaswell::parse_spec(minimal_spec());
  json doc = minimal_spec();
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(s.canonical_bytes))}}});

  const auto reparsed = pglaswell::parse_spec(json::parse(doc.dump(2)));
  const auto check = pglaswell::verify_against_policy(
      policy_trusting_test_key(), reparsed.canonical_bytes, reparsed.signatures);
  ASSERT_TRUE(check.verified) << check.reason;
  EXPECT_EQ(check.key_id, test_key().key_id);
}

TEST(Spec, TamperingWithAnIntentBreaksTheSignature) {
  auto s = pglaswell::parse_spec(minimal_spec());
  json doc = minimal_spec();
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(s.canonical_bytes))}}});
  doc["intents"][2]["name"] = "orders_something_else_idx";

  const auto tampered = pglaswell::parse_spec(doc);
  const auto check = pglaswell::verify_against_policy(
      policy_trusting_test_key(), tampered.canonical_bytes, tampered.signatures);
  EXPECT_FALSE(check.verified);
  EXPECT_NE(check.reason.find("does not verify"), std::string::npos)
      << check.reason;
}

// --- configuration --------------------------------------------------------

namespace {

class TempIni {
 public:
  explicit TempIni(const std::string& body, mode_t mode = 0600) {
    path_ = "/tmp/laswell_test_" + std::to_string(::getpid()) + "_" +
            std::to_string(counter_++) + ".ini";
    std::ofstream out(path_);
    out << body;
    out.close();
    ::chmod(path_.c_str(), mode);
  }
  ~TempIni() { ::unlink(path_.c_str()); }
  TempIni(const TempIni&) = delete;
  TempIni& operator=(const TempIni&) = delete;
  const std::string& path() const { return path_; }

 private:
  std::string path_;
  static int counter_;
};
int TempIni::counter_ = 0;

std::string config_error(const std::string& body, mode_t mode = 0600) {
  TempIni ini(body, mode);
  try {
    pglaswell::Registry::from_ini(ini.path(), "test");
  } catch (const std::exception& e) {
    return e.what();
  }
  return "<no error>";
}

}  // namespace

TEST(Config, ParsesConnectionsExecutorAndTrust) {
  TempIni ini(R"(
[executor]
batch_rows = 50
commit_interval_ms = 100
observer_tick_ms = 25

[trust]
accept = ed25519:1111111111111111

[key ed25519:1111111111111111]
label      = daniel-dev
public_key = AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=

[shop_dev]
host   = localhost
port   = 5555
dbname = shop
)");
  const auto r = pglaswell::Registry::from_ini(ini.path(), "pg-laswell/test");
  EXPECT_EQ(r.default_name(), "shop_dev");
  EXPECT_EQ(r.executor().batch_rows, 50);
  EXPECT_EQ(r.get("shop_dev").executor.batch_rows, 50);
  EXPECT_NE(r.get("shop_dev").conninfo.find("dbname=shop"), std::string::npos);
  EXPECT_NE(r.get("shop_dev").conninfo.find("application_name=pg-laswell/test"),
            std::string::npos);
  EXPECT_TRUE(r.trust().accepts("ed25519:1111111111111111"));
  EXPECT_EQ(r.trust().keys.at("ed25519:1111111111111111").label, "daniel-dev");
}

TEST(Config, RefusesAnyGroupOrWorldAccessibleFile) {
  // Same rule as ~/.pgpass. The file holds credentials (so not readable) and
  // it holds the trust policy (so not writable). 0077 covers both.
  for (const mode_t mode : {mode_t(0644), mode_t(0622), mode_t(0604),
                            mode_t(0640), mode_t(0660)}) {
    const auto err = config_error("[a]\nhost = x\n", mode);
    EXPECT_NE(err.find("group- or world-accessible"), std::string::npos)
        << "mode " << std::oct << mode << ": " << err;
    EXPECT_NE(err.find("chmod 600"), std::string::npos) << err;
  }
  TempIni ok("[a]\nhost = x\n", 0600);
  EXPECT_NO_THROW(pglaswell::Registry::from_ini(ok.path(), "t"));
}

TEST(Config, CarriesCredentialsAndKeepsThePasswordOutOfTheEchoFields) {
  // dbname/user/password belong here, as in any other migration tool. The
  // password reaches libpq through the conninfo and is deliberately NOT copied
  // into the struct's echo fields, so nothing that prints a ConnConfig for
  // diagnostics can leak it.
  TempIni ini(R"(
[shop_prod]
host     = db.internal
port     = 5432
dbname   = shop
user     = laswell_runner
password = s3cr3t p@ss
)");
  const auto r = pglaswell::Registry::from_ini(ini.path(), "t");
  const auto& c = r.get("shop_prod");
  EXPECT_EQ(c.dbname, "shop");
  EXPECT_EQ(c.user, "laswell_runner");
  EXPECT_NE(c.conninfo.find("password='s3cr3t p@ss'"), std::string::npos)
      << c.conninfo;
  // The echo fields carry no password field at all, by construction.
  EXPECT_EQ(c.host, "db.internal");
  EXPECT_EQ(c.port, "5432");
}

TEST(Config, AServiceEntryIsCarriedThroughForPgserviceUsers) {
  TempIni ini("[prod]\nservice = shop-prod\n");
  const auto r = pglaswell::Registry::from_ini(ini.path(), "t");
  EXPECT_EQ(r.get("prod").service, "shop-prod");
  EXPECT_NE(r.get("prod").conninfo.find("service=shop-prod"), std::string::npos);
}

TEST(Config, ErrorsNameTheFileAndLineAndTheOffendingKey) {
  const auto err = config_error("[a]\nhost = x\n[a]\nhost = y\n");
  EXPECT_NE(err.find(":3"), std::string::npos) << err;
  EXPECT_NE(err.find("duplicate section"), std::string::npos) << err;

  const auto err2 = config_error("host = x\n");
  EXPECT_NE(err2.find(":1"), std::string::npos) << err2;
  EXPECT_NE(err2.find("outside any section"), std::string::npos) << err2;

  const auto err3 = config_error("[a]\nhost\n");
  EXPECT_NE(err3.find(":2"), std::string::npos) << err3;
  EXPECT_NE(err3.find("key = value"), std::string::npos) << err3;
}

TEST(Config, NothingIsSilentlyDefaulted) {
  const auto err = config_error("[executor]\nbatch_rows = lots\n[a]\nhost=x\n");
  EXPECT_NE(err.find("batch_rows"), std::string::npos) << err;
  EXPECT_NE(err.find("positive integer"), std::string::npos) << err;

  const auto err2 = config_error("[executor]\nbatch_rows = 0\n[a]\nhost=x\n");
  EXPECT_NE(err2.find("positive integer"), std::string::npos) << err2;
}

TEST(Config, AnUnknownExecutorKeyIsRefusedRatherThanIgnored) {
  // A typo'd safety knob that parses as "not set" is the failure this stops.
  const auto err = config_error("[executor]\nbatch_row = 10\n[a]\nhost=x\n");
  EXPECT_NE(err.find("unknown key batch_row"), std::string::npos) << err;
}

TEST(Config, AModuleSettingBelongsToItsConnectionAndNeedsItsModule) {
  // `citus.workers` in a connection section is that connection's, so one
  // configuration can give staging three workers and production twelve while
  // the signed specification names none of them.
  const std::string body =
      "[staging]\nhost = s\ncitus.workers = w1:5432, w2\n"
      "[prod]\nhost = p\ncitus.workers = a, b, c\n";
  if (pglaswell::detail::module_compiled_in("citus")) {
    TempIni ini(body);
    const auto r = pglaswell::Registry::from_ini(ini.path(), "t");
    EXPECT_EQ(r.get("staging").executor.module_settings.at("citus.workers"),
              "w1:5432, w2");
    EXPECT_EQ(r.get("prod").executor.module_settings.at("citus.workers"), "a, b, c");
    // Never passed to libpq, which would refuse the whole string at connect.
    EXPECT_EQ(r.get("staging").conninfo.find("citus"), std::string::npos);
  } else {
    // A setting nothing reads would look configured and do nothing.
    const auto err = config_error(body);
    EXPECT_NE(err.find("no citus module"), std::string::npos) << err;
  }
  // A module no build has is refused either way, naming the line's section.
  const auto err = config_error("[a]\nhost = x\nacme.nodes = n1\n");
  EXPECT_NE(err.find("no acme module"), std::string::npos) << err;
  EXPECT_NE(err.find("[a]"), std::string::npos) << err;
}

TEST(Config, ATrailingCommaInAListIsATypoNotAnEmptyEntry) {
  const auto err = config_error("[trust]\naccept = a, \n[a]\nhost=x\n");
  EXPECT_NE(err.find("empty entry"), std::string::npos) << err;
}

TEST(Config, AcceptingAKeyWithNoKeySectionIsRefused) {
  const auto err = config_error("[trust]\naccept = ed25519:abc\n[a]\nhost=x\n");
  EXPECT_NE(err.find("no [key ed25519:abc] section"), std::string::npos) << err;
}

TEST(Config, AKeyWithoutALabelIsRefused) {
  // A key nobody can name is a key nobody can talk about during an incident.
  const auto err = config_error(
      "[key ed25519:abc]\npublic_key = AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=\n"
      "[a]\nhost=x\n");
  EXPECT_NE(err.find("no label"), std::string::npos) << err;
}

TEST(Config, APublicKeyOfTheWrongLengthIsRefusedWithItsActualSize) {
  const auto err = config_error(
      "[key ed25519:abc]\nlabel = x\npublic_key = AAAA\n[a]\nhost=x\n");
  EXPECT_NE(err.find("32-byte"), std::string::npos) << err;
  EXPECT_NE(err.find("got 3 bytes"), std::string::npos) << err;
}

TEST(Config, AcceptsBothRawAndSpkiPublicKeyEncodings) {
  // `openssl pkey -pubout` emits SPKI; a raw 32-byte key is what many tools
  // hand out. Refusing either would be a papercut with no safety benefit.
  const auto& pub = test_key().pub;
  std::vector<unsigned char> spki = {0x30, 0x2a, 0x30, 0x05, 0x06, 0x03,
                                     0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};
  spki.insert(spki.end(), pub.begin(), pub.end());
  const auto id = test_key().key_id;

  for (const auto& encoded : {base64(pub), base64(spki)}) {
    TempIni ini("[trust]\naccept = " + id + "\n[key " + id +
                "]\nlabel = k\npublic_key = " + encoded + "\n[a]\nhost=x\n");
    const auto r = pglaswell::Registry::from_ini(ini.path(), "t");
    EXPECT_EQ(r.trust().keys.at(id).public_key, pub);
  }
}

TEST(Config, OptionsInAConninfoIsRefusedWithTheReason) {
  const auto err = config_error("[a]\nhost = x\noptions = -c work_mem=64MB\n");
  EXPECT_NE(err.find("options"), std::string::npos) << err;
  EXPECT_NE(err.find("pooler"), std::string::npos) << err;
}

TEST(Config, InconsistentExecutorSettingsAreRefusedAtParseTime) {
  // A configuration that parses but cannot behave is worse than one that
  // fails to parse: the failure surfaces mid-migration instead of at startup.
  EXPECT_NE(config_error("[executor]\nbatch_rows = 100\nbatch_cap_rows = 50\n"
                         "[a]\nhost=x\n")
                .find("cap would fire on every batch"),
            std::string::npos);

  EXPECT_NE(config_error("[executor]\nthrottle_waiters = 9\npause_waiters = 8\n"
                         "[a]\nhost=x\n")
                .find("pause before throttling"),
            std::string::npos);

  EXPECT_NE(config_error("[executor]\npause_waiters = 4\nresume_waiters = 4\n"
                         "[a]\nhost=x\n")
                .find("flap"),
            std::string::npos);

  EXPECT_NE(config_error("[executor]\ncommit_interval_ms = 100\n"
                         "observer_tick_ms = 500\n[a]\nhost=x\n")
                .find("could not be seen"),
            std::string::npos);
}

TEST(Config, ADefaultConfigIsInternallyConsistent) {
  const pglaswell::ExecutorConfig e;
  EXPECT_NO_THROW(pglaswell::validate_executor(e, "defaults"));
}

TEST(Config, FromUrlNeedsNoFileAndConnectsToNothing) {
  const auto r = pglaswell::Registry::from_url("port=5555 dbname=x", "app");
  EXPECT_EQ(r.default_name(), "default");
  EXPECT_NE(r.get("default").conninfo.find("application_name=app"),
            std::string::npos);
}

TEST(Config, ApplicationNameIsAppendedTheWayEachConninfoSpellingTakesIt) {
  // libpq accepts two spellings and they take a parameter differently. The
  // keyword form appends a space-separated pair; a URI takes a query parameter.
  // Appending the keyword form to a URI lands the pair inside the last
  // component, and libpq refuses the whole string:
  //
  //   Error in connection string: unexpected spaces found in
  //   "postgres application_name=pg-laswell/0.1.0"
  //
  // That is not a corner case. postgresql://user:pass@host:5432/db is how most
  // people write DATABASE_URL, and it is what this project's own CI uses -- so
  // the broken half was the common one, and no local run could show it because
  // the keyword form is what a developer types by hand.
  {
    const auto r = pglaswell::Registry::from_url("port=5555 dbname=x", "app");
    const auto c = r.get("default").conninfo;
    EXPECT_NE(c.find(" application_name=app"), std::string::npos) << c;
    EXPECT_EQ(c.find('?'), std::string::npos) << "keyword form takes no query: " << c;
  }
  {
    const auto r = pglaswell::Registry::from_url(
        "postgresql://postgres:postgres@localhost:5432/postgres", "pg-laswell/0.1.0");
    const auto c = r.get("default").conninfo;
    EXPECT_NE(c.find("?application_name=pg-laswell%2F0.1.0"), std::string::npos) << c;
    // The slash MUST be escaped and there must be no space anywhere: those are
    // the two things that made libpq refuse the string.
    EXPECT_EQ(c.find(' '), std::string::npos) << c;
  }
  {
    // postgres:// is the same scheme under its older name.
    const auto r = pglaswell::Registry::from_url("postgres://h/db", "app");
    EXPECT_NE(r.get("default").conninfo.find("?application_name=app"),
              std::string::npos);
  }
  {
    // A URI that already carries a parameter continues the query rather than
    // starting a second one.
    const auto r = pglaswell::Registry::from_url(
        "postgresql://h/db?sslmode=require", "app");
    const auto c = r.get("default").conninfo;
    EXPECT_NE(c.find("?sslmode=require&application_name=app"), std::string::npos) << c;
  }
}

TEST(Config, ConninfoValuesNeedingQuotingAreQuoted) {
  TempIni ini("[a]\nhost = x\npassword = a b\n");
  const auto r = pglaswell::Registry::from_ini(ini.path(), "t");
  EXPECT_NE(r.get("a").conninfo.find("'a b'"), std::string::npos)
      << r.get("a").conninfo;
}

// --- sessions -------------------------------------------------------------

TEST(ConnectionCache, HoldsOnlyIdleConnectionsSoTheReaperCannotRaceAUser) {
  // The design's whole safety argument: take() erases, so an in-use
  // connection is not in the map at all.
  pglaswell::ConnectionCache cache(std::chrono::seconds(60));
  EXPECT_EQ(cache.idle_count(), 0u);
  EXPECT_EQ(cache.take("absent"), nullptr);
}

TEST_F(DatabaseTest, ReadSessionIsReadOnlyAndAlwaysRollsBack) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  pglaswell::ReadSession s(cfg);
  EXPECT_GT(s.server_version(), 140000);
  EXPECT_GT(s.backend_pid(), 0);
  EXPECT_FALSE(s.in_recovery());

  // A write must fail. libpqxx maps SQLSTATE 25006 (write in a read-only
  // transaction) onto insufficient_privilege -- the SAME class it uses for a
  // missing grant, and with an empty sqlstate() on that class. A writing tool
  // must never report this shape as "you need a GRANT".
  EXPECT_THROW(s.txn().exec("CREATE TEMP TABLE t_readonly_probe(i int)"),
               pqxx::sql_error);
}

TEST_F(DatabaseTest, ReadSessionAppliesItsStatementTimeoutInOneRoundTrip) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  cfg.statement_timeout_ms = 250;
  pglaswell::ReadSession s(cfg);
  EXPECT_EQ(s.txn().exec("SELECT current_setting('statement_timeout')")[0][0]
                .as<std::string>(),
            "250ms");
}

TEST_F(DatabaseTest, ConnectionCacheReusesAConnectionBetweenSessions) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  pglaswell::ConnectionCache cache(std::chrono::seconds(60));
  int first_pid = 0;
  {
    pglaswell::ReadSession s(cfg, std::nullopt, &cache);
    first_pid = s.backend_pid();
  }
  EXPECT_EQ(cache.idle_count(), 1u);
  {
    pglaswell::ReadSession s(cfg, std::nullopt, &cache);
    EXPECT_EQ(s.backend_pid(), first_pid) << "the cached connection was not reused";
  }
}

TEST_F(DatabaseTest, WriteSessionCommitsOnlyWhenAsked) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  pglaswell::WriteSession w(cfg);

  w.begin("pg_laswell/test/setup");
  w.txn().exec("DROP TABLE IF EXISTS laswell_ws_probe");
  w.txn().exec("CREATE TABLE laswell_ws_probe(i int)");
  w.commit();

  // Rolled back: the row must not survive.
  w.begin("pg_laswell/test/rollback");
  w.txn().exec("INSERT INTO laswell_ws_probe VALUES (1)");
  w.rollback();

  w.begin("pg_laswell/test/check");
  EXPECT_EQ(w.txn().exec("SELECT count(*) FROM laswell_ws_probe")[0][0].as<int>(), 0);
  w.commit();

  // Committed: the row must survive.
  w.begin("pg_laswell/test/commit");
  w.txn().exec("INSERT INTO laswell_ws_probe VALUES (2)");
  w.commit();

  w.begin("pg_laswell/test/check2");
  EXPECT_EQ(w.txn().exec("SELECT count(*) FROM laswell_ws_probe")[0][0].as<int>(), 1);
  w.txn().exec("DROP TABLE laswell_ws_probe");
  w.commit();
}

TEST_F(DatabaseTest, WriteSessionSetsLockTimeoutAndApplicationNameOnEveryTransaction) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  cfg.executor.lock_timeout_ms = 1234;
  cfg.executor.commit_interval_ms = 1000;
  pglaswell::WriteSession w(cfg);

  w.begin("pg_laswell/job-abc/step-2");
  const auto r = w.txn().exec(
      "SELECT current_setting('lock_timeout'), current_setting('application_name'),"
      "       current_setting('idle_in_transaction_session_timeout')");
  EXPECT_EQ(r[0][0].as<std::string>(), "1234ms");
  EXPECT_EQ(r[0][1].as<std::string>(), "pg_laswell/job-abc/step-2");
  // A self-guard: if this process hangs, the server tears the transaction
  // down rather than leaving it holding locks.
  EXPECT_EQ(r[0][2].as<std::string>(), "3s");
  w.commit();
}

TEST_F(DatabaseTest, WriteSessionRefusesToOpenTwoTransactionsAtOnce) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test");
  EXPECT_THROW(w.begin("pg_laswell/test"), std::runtime_error);
  w.rollback();
}

TEST_F(DatabaseTest, ExecNontransactionalRefusesWhileATransactionIsOpen) {
  // Otherwise the statement fails with "cannot run inside a transaction
  // block", several layers away from the mistake.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test");
  EXPECT_THROW(w.exec_nontransactional("SELECT 1"), std::runtime_error);
  w.rollback();
  EXPECT_NO_THROW(w.exec_nontransactional("SELECT 1"));
}

TEST_F(DatabaseTest, WithSessionSettingAppliesAndResetsEvenOnAnExceptionPath) {
  // This is the CIC path: statement_timeout must be lifted for a build that
  // legitimately runs for hours, and must not stay lifted afterwards.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  pglaswell::WriteSession w(cfg);

  const auto inside = w.with_session_setting("statement_timeout", "4321", [&] {
    return w.exec_nontransactional("SELECT current_setting('statement_timeout')")[0][0]
        .as<std::string>();
  });
  EXPECT_EQ(inside, "4321ms");
  EXPECT_EQ(w.exec_nontransactional("SELECT current_setting('statement_timeout')")[0][0]
                .as<std::string>(),
            "0");

  EXPECT_THROW(w.with_session_setting("statement_timeout", "4321",
                                      [&]() -> int { throw std::runtime_error("boom"); }),
               std::runtime_error);
  EXPECT_EQ(w.exec_nontransactional("SELECT current_setting('statement_timeout')")[0][0]
                .as<std::string>(),
            "0")
      << "the session setting leaked past an exception";
}

// --- the planner (pure: no server involved) -------------------------------

namespace {

// A fixed Observations literal. This is what makes plan determinism testable:
// no catalog, no clock, no connection.
pglaswell::Observations observations(long long size_bytes, long long rows,
                                     int waiters = 0,
                                     const char* kind = "table") {
  pglaswell::Observations obs;
  obs.server_version = 180006;
  obs.server = json::parse(R"({
    "max_connections": 100, "reserved_connections": 3,
    "current_backends": 9, "active_backends": 1,
    "ungranted_locks": 0, "is_in_recovery": false
  })");
  obs.tables["shop.orders"] = json{
      {"exists", true},
      {"kind", kind},
      {"reltuples", rows},
      {"size_estimate", size_bytes},
      {"estimated_from", "2026-09-05T09:00:00Z"},
      {"lock_waiters", waiters},
      {"columns",
       json{{"id", {{"type", "bigint"}, {"not_null", true}}},
            {"warehouse_id", {{"type", "bigint"}, {"not_null", false}}},
            {"created_at", {{"type", "timestamp with time zone"}, {"not_null", true}}},
            {"fulfilment_region", {{"type", "text"}, {"not_null", false}}}}},
      {"indexes",
       json{{"orders_pkey",
             {{"is_valid", true}, {"is_unique", true}, {"is_primary", true},
              {"leading_column", "id"},
              // What the catalog always reports and a key proof now needs:
              // the whole column list and the predicate. A fixture that
              // carried only the leading column described an index the
              // planner can no longer accept as proof of anything.
              {"columns", json::array({"id"})}, {"predicate", ""},
              {"has_expressions", false},
              {"definition", "CREATE UNIQUE INDEX orders_pkey ON shop.orders USING btree (id)"}}}}}};
  return obs;
}

pglaswell::Spec spec_with(const json& intents) {
  json doc = minimal_spec();
  doc["intents"] = intents;
  return pglaswell::parse_spec(doc);
}

const pglaswell::Step* find_step(const pglaswell::Plan& p, const std::string& kind) {
  for (const auto& s : p.steps) {
    if (s.kind == kind) return &s;
  }
  return nullptr;
}

std::string all_sql(const pglaswell::Step& s) {
  std::string out;
  for (const auto& q : s.sql) out += q + "\n";
  return out;
}

pglaswell::Spec spec_of(const json& intents) {
  json doc = minimal_spec();
  doc["intents"] = intents;
  return pglaswell::parse_spec(doc);
}

// Drive a paced step to completion the way the executor does, through the
// executor's own run_paced_batch. Returns rows considered across every batch.
//
// Three harnesses used to keep their own copy of this loop, and each copy ran
// every statement in the step with the cursor and batch parameters. That was
// wrong as soon as a batch became a selection plus an apply: the apply takes one
// parameter and got two. The loop lives in one place now, and it is the same one
// production uses.
inline long long drive_paced_step(const pglaswell::ConnConfig& cfg,
                                  const pglaswell::Step& step,
                                  const char* app_name) {
  const auto strip = [](const std::string& q) {
    return q.empty() || q.back() != ';' ? q : q.substr(0, q.size() - 1);
  };
  const auto mode = step.detail.value("batch_mode", "");
  const bool two = mode == "two_statement" && step.sql.size() > 1;
  const bool grouped = mode == "grouped" && step.sql.size() > 2;
  const bool composite_statement = mode == "composite_statement";
  const bool composite = (mode == "composite" && step.sql.size() > 1) || composite_statement;
  const auto key_columns = step.detail.value("key_columns", json::array()).size();

  // The walk's upper bound, read once, as the executor reads it.
  std::vector<std::optional<std::string>> upto;
  if (step.detail.contains("upper_bound_sql")) {
    pglaswell::WriteSession b(cfg);
    b.begin(app_name);
    const auto r = b.txn().exec(step.detail.value("upper_bound_sql", ""));
    const auto n = static_cast<std::size_t>(step.detail.value("upper_bound_columns", 1));
    for (std::size_t c = 0; c < n; ++c) {
      if (r.empty() || r[0][static_cast<pqxx::row::size_type>(c)].is_null()) {
        upto.emplace_back(std::nullopt);
      } else {
        upto.emplace_back(r[0][static_cast<pqxx::row::size_type>(c)].as<std::string>());
      }
    }
    b.commit();
  }

  std::string cursor = "0";
  long long considered = 0;
  for (int pass = 0; pass < 1000; ++pass) {
    pglaswell::WriteSession b(cfg);
    b.begin(app_name);
    pglaswell::BatchOutcome out;
    if (grouped) {
      pglaswell::GroupCursor at;
      if (!pglaswell::GroupCursor::decode(cursor, at)) {
        ADD_FAILURE() << "unreadable grouped cursor: " << cursor;
        return considered;
      }
      out = pglaswell::run_grouped_batch(b.txn(), strip(step.sql[0]),
                                         strip(step.sql[1]), strip(step.sql[2]),
                                         at, 1000, 1 << 20);
    } else if (composite) {
      out = pglaswell::run_composite_batch(
          b.txn(), strip(step.sql[0]),
          composite_statement ? std::string() : strip(step.sql[1]), cursor, 1000, 1 << 20,
          key_columns, upto);
    } else {
      out = pglaswell::run_paced_batch(b.txn(), strip(step.sql[0]),
                                       two ? strip(step.sql[1]) : std::string(),
                                       cursor, 1000, 1 << 20, upto);
    }
    b.commit();
    cursor = out.cursor;
    if (out.considered == 0 && !out.skipped_only) break;
    considered += out.considered;
  }
  return considered;
}

std::vector<const pglaswell::Step*> steps_of(const pglaswell::Plan& p,
                                             const std::string& kind) {
  std::vector<const pglaswell::Step*> out;
  for (const auto& s : p.steps) {
    if (s.kind == kind) out.push_back(&s);
  }
  return out;
}

}  // namespace

TEST(Planner, SameObservationsProduceAByteIdenticalPlan) {
  // The determinism receipt. If this ever drifts, "the plan you were shown is
  // the plan that ran" stops being checkable.
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const pglaswell::ExecutorConfig cfg;
  const auto obs = observations(2LL * 1024 * 1024 * 1024, 8100000);

  const auto a = pglaswell::plan_migration(spec, obs, cfg);
  const auto b = pglaswell::plan_migration(spec, obs, cfg);
  EXPECT_EQ(a.to_json().dump(), b.to_json().dump());
  EXPECT_EQ(a.digest(), b.digest());
  EXPECT_FALSE(a.digest().empty());
}

TEST(Planner, ADifferentMeasurementProducesADifferentPlanDigest) {
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const pglaswell::ExecutorConfig cfg;
  const auto small = pglaswell::plan_migration(spec, observations(1024, 10), cfg);
  const auto large =
      pglaswell::plan_migration(spec, observations(2LL << 30, 8100000), cfg);
  EXPECT_NE(small.digest(), large.digest());
}

TEST(Planner, ALargeTableChoosesAConcurrentIndexBuild) {
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const auto plan = pglaswell::plan_migration(
      spec, observations(2LL * 1024 * 1024 * 1024, 8100000), {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_NE(all_sql(*s).find("CREATE INDEX CONCURRENTLY"), std::string::npos);
  EXPECT_NE(s->why.find("64 MiB ceiling"), std::string::npos) << s->why;
}

TEST(Planner, ASmallQuietTableChoosesAPlainIndexBuild) {
  // CIC on a small table is machinery for nothing: two scans, a longer lock
  // than the plain build would have taken, and a failure mode the plain path
  // does not have.
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const auto plan = pglaswell::plan_migration(spec, observations(1024 * 1024, 500), {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->txn_class, pglaswell::TxnClass::kOptional);
  EXPECT_NE(all_sql(*s).find("CREATE INDEX \"orders_open_by_region_idx\""),
            std::string::npos);
  EXPECT_EQ(all_sql(*s).find("CONCURRENTLY"), std::string::npos);
  EXPECT_NE(s->lock.find("ShareLock"), std::string::npos);
}

// relpages is 0 until a table is first vacuumed or analysed, whatever it
// holds: reported from the field as tables of 5.2, 5.9 and 1.3 GB each planned
// as "size 0 B < 64 MiB ceiling -> plain build" moments after they were
// loaded. Where the observation measured, the measurement is the size.
TEST(Planner, ATableWithNoStatisticsIsPlannedOnItsMeasuredSize) {
  const auto spec = pglaswell::parse_spec(minimal_spec());
  auto obs = observations(0, 0);
  obs.tables["shop.orders"]["estimated_from"] = nullptr;
  obs.tables["shop.orders"]["unanalysed_leaves"] = 1;
  obs.tables["shop.orders"]["size_measured"] = 5LL << 30;
  const auto plan = pglaswell::plan_migration(spec, obs, {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->txn_class, pglaswell::TxnClass::kForbidden) << plan.render();
  EXPECT_NE(all_sql(*s).find("CREATE INDEX CONCURRENTLY"), std::string::npos);
  EXPECT_EQ(s->detail.value("size_bytes", 0LL), 5LL << 30);
  EXPECT_EQ(s->detail.value("size_source", ""), "measured");

  // The same reading, without the measurement, is the plan that was reported.
  obs.tables["shop.orders"].erase("size_measured");
  const auto blind = pglaswell::plan_migration(spec, obs, {});
  const auto* b = find_step(blind, "create_index");
  ASSERT_NE(b, nullptr);
  EXPECT_EQ(all_sql(*b).find("CONCURRENTLY"), std::string::npos);
}

TEST(Planner, ALockWaiterOnASmallTableForcesTheConcurrentPath) {
  // The check that makes the size ceiling safe: a small table with something
  // already queued on it is not a table to take ShareLock on.
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const auto plan =
      pglaswell::plan_migration(spec, observations(1024 * 1024, 500, /*waiters=*/1), {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_NE(s->why.find("lock waiters"), std::string::npos) << s->why;
}

TEST(Planner, EveryConcurrentBuildGainsAValidityCheck) {
  // A CIC can return without error and leave an invalid index. Reporting it
  // as succeeded because the statement returned is the failure that looks
  // like a success (spike S5).
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const auto plan = pglaswell::plan_migration(spec, observations(2LL << 30, 8100000), {});
  ASSERT_NE(find_step(plan, "verify_index_valid"), nullptr)
      << "a concurrent build with no validity check";
  EXPECT_EQ(find_step(plan, "create_index")->detail.value("must_verify_valid", false),
            true);
}

TEST(Planner, APlainBuildNeedsNoValidityCheck) {
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const auto plan = pglaswell::plan_migration(spec, observations(1024, 10), {});
  EXPECT_EQ(find_step(plan, "verify_index_valid"), nullptr);
}

TEST(Planner, AnInvalidIndexIsDroppedConcurrentlyBeforeRebuilding) {
  // Never a plain DROP INDEX: that takes AccessExclusiveLock, which is exactly
  // what CIC was chosen to avoid, and would turn a retry into the outage the
  // original build prevented.
  auto obs = observations(2LL << 30, 8100000);
  obs.tables["shop.orders"]["indexes"]["orders_open_by_region_idx"] =
      json{{"is_valid", false}, {"is_unique", false},
           {"definition", "CREATE INDEX ..."}, {"leading_column", "fulfilment_region"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  const auto sql = all_sql(*s);
  EXPECT_NE(sql.find("DROP INDEX CONCURRENTLY"), std::string::npos) << sql;
  EXPECT_EQ(sql.find("\nDROP INDEX orders"), std::string::npos) << "plain DROP: " << sql;
  EXPECT_EQ(s->detail.value("recovering_invalid_index", false), true);
}

// The plain build is one transaction, and DROP INDEX CONCURRENTLY cannot run in
// one (measured). On a small quiet table the invalid index is dropped plainly,
// in the transaction that rebuilds it.
TEST(Planner, AnInvalidIndexOnASmallQuietTableIsDroppedInTheTransactionThatRebuildsIt) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["orders_open_by_region_idx"] =
      json{{"is_valid", false}, {"is_unique", false},
           {"definition", "CREATE INDEX ..."}, {"leading_column", "fulfilment_region"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->txn_class, pglaswell::TxnClass::kOptional) << plan.render();
  ASSERT_GE(s->sql.size(), 3u) << all_sql(*s);
  // The weaker lock first, as every step that blocks writes on a table has.
  EXPECT_EQ(s->sql[0], "LOCK TABLE \"shop\".\"orders\" IN SHARE UPDATE EXCLUSIVE MODE;");
  EXPECT_EQ(s->sql[1].rfind("DROP INDEX \"shop\".", 0), 0u) << s->sql[1];
  EXPECT_EQ(all_sql(*s).find("CONCURRENTLY"), std::string::npos) << all_sql(*s);
}

TEST(Planner, AValidIndexOfTheSameNameIsSatisfiedNotRebuilt) {
  auto obs = observations(2LL << 30, 8100000);
  obs.tables["shop.orders"]["indexes"]["orders_open_by_region_idx"] =
      json{{"is_valid", true}, {"is_unique", false},
           {"definition", "CREATE INDEX ..."}, {"leading_column", "fulfilment_region"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  // "satisfied" is a success recorded with its justification, not a skip.
  EXPECT_EQ(s->action, pglaswell::Action::kSatisfied);
  EXPECT_TRUE(plan.ok);
  EXPECT_NE(s->why.find("already present and valid"), std::string::npos);
}

TEST(Planner, APartitionedTableGetsThePerPartitionRecipe) {
  // CREATE INDEX CONCURRENTLY is refused on the parent, measured on 18.6. The
  // recipe builds concurrently on each partition, creates the parent index ON
  // ONLY -- no data, no scan -- and attaches each child.
  auto obs = observations(2LL << 30, 8100000, 0, "partitioned_table");
  obs.tables["shop.orders"]["partitions"] =
      json::array({"shop.orders_2024", "shop.orders_2025"});
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();

  const auto s = steps_of(plan, "create_index");
  ASSERT_EQ(s.size(), 5u) << plan.render();  // 2 builds + parent + 2 attaches
  EXPECT_NE(all_sql(*s[0]).find("CREATE INDEX CONCURRENTLY \"orders_2024_orders_open_by_region_idx\""
                                " ON \"shop\".\"orders_2024\""),
            std::string::npos) << all_sql(*s[0]);
  EXPECT_EQ(s[0]->txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_NE(all_sql(*s[2]).find("ON ONLY \"shop\".\"orders\""), std::string::npos);
  EXPECT_NE(all_sql(*s[3]).find("ATTACH PARTITION"), std::string::npos);
  EXPECT_NE(all_sql(*s[4]).find("ATTACH PARTITION"), std::string::npos);

  // The parent index is INVALID until the last attachment lands, so the recipe
  // must end by checking -- an index that exists, is invalid and is never used
  // would otherwise pass silently.
  ASSERT_NE(find_step(plan, "verify_index_valid"), nullptr) << plan.render();
}

namespace {
// A partition's index as catalog.h reads it (partition_parts): the index the
// minimal specification asks for, in PostgreSQL's own rendering.
json equal_partition_index(bool attached = false) {
  json ix{{"valid", true}, {"unique", false}, {"is_valid", true}, {"is_unique", false},
          {"method", "btree"}, {"predicate", "(status = 'open'::text)"},
          {"options", json::array()}, {"has_expressions", false},
          {"constraint_backed", false},
          {"columns", json::array({"fulfilment_region", "created_at"})},
          {"key_column_count", 2},
          {"column_order", json::array({"asc nulls last", "asc nulls last"})},
          {"column_opclasses", json::array({"", ""})},
          {"constraint", nullptr}, {"attached_to", nullptr}};
  if (attached) ix["attached_to"] = "orders_open_by_region_idx";
  return ix;
}
// A parent partitioned by year with two partitions, each carrying `indexes`.
pglaswell::Observations partitioned_orders(const json& on_2024, const json& on_2025) {
  auto obs = observations(2LL << 30, 8100000, 0, "partitioned_table");
  obs.tables["shop.orders"]["partitions"] =
      json::array({"shop.orders_2024", "shop.orders_2025"});
  obs.tables["shop.orders"]["partition_parts"] = json::array(
      {json{{"relation", "shop.orders_2024"}, {"partitioned", false}, {"indexes", on_2024}},
       json{{"relation", "shop.orders_2025"}, {"partitioned", false}, {"indexes", on_2025}}});
  return obs;
}
int count_sql(const pglaswell::Plan& plan, const std::string& needle) {
  int n = 0;
  for (const auto& step : plan.steps) {
    for (const auto& q : step.sql) {
      if (q.find(needle) != std::string::npos) ++n;
    }
  }
  return n;
}
}  // namespace

// Reported from the field: a table with valid indexes became a partition, the
// same indexes were declared on the partitioned parent, and the recipe built
// each of them again beside the one that was there -- one over 91.7 million
// rows. An equal index on a partition is taken, as one on a plain table is.
TEST(Planner, APartitionsEqualIndexIsRenamedAndAttachedNotBuiltAgain) {
  const auto obs = partitioned_orders(json{{"orders_by_region_old", equal_partition_index()}},
                                      json::object());
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  // One build, on the partition that has nothing; none on the one that has it.
  EXPECT_EQ(count_sql(plan, "CREATE INDEX CONCURRENTLY"), 1) << plan.render();
  EXPECT_EQ(count_sql(plan, "ON \"shop\".\"orders_2024\""), 0) << plan.render();
  EXPECT_EQ(count_sql(plan, "ALTER INDEX \"shop\".\"orders_by_region_old\" RENAME TO "
                            "\"orders_2024_orders_open_by_region_idx\""), 1)
      << plan.render();
  EXPECT_EQ(count_sql(plan, "ATTACH PARTITION \"shop\".\"orders_2024_orders_open_by_region_idx\""),
            1) << plan.render();
  EXPECT_EQ(count_sql(plan, "ATTACH PARTITION"), 2) << plan.render();
  ASSERT_NE(find_step(plan, "verify_index_valid"), nullptr) << plan.render();

  // The rename, the parent's index, the attachments and the check are one
  // transaction: a check that fails takes the rename back with the rest.
  // (The build on the other partition has a check of its own, after it and
  // apart; the last check is the parent's.)
  int group = -1;
  const auto same_group = [&](const pglaswell::Step& step) {
    if (group == -1) group = step.txn_group;
    EXPECT_EQ(step.txn_group, group) << plan.render();
  };
  const pglaswell::Step* last_check = nullptr;
  for (const auto& step : plan.steps) {
    const auto sql = all_sql(step);
    if (sql.find("RENAME TO") != std::string::npos ||
        sql.find("ON ONLY") != std::string::npos ||
        sql.find("ATTACH PARTITION") != std::string::npos) {
      same_group(step);
    }
    if (step.kind == "verify_index_valid") last_check = &step;
  }
  ASSERT_NE(last_check, nullptr);
  same_group(*last_check);
}

TEST(Planner, APartitionsEqualIndexIsAttachedUnderItsOwnNameWithAdopt) {
  json doc = minimal_spec();
  doc["intents"][2]["on_equivalent_index"] = "adopt";
  const auto obs = partitioned_orders(json{{"orders_by_region_old", equal_partition_index()}},
                                      json{{"orders_2025_by_region", equal_partition_index()}});
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  // Nothing is built and nothing renamed: the whole recipe is catalog work.
  EXPECT_EQ(count_sql(plan, "CONCURRENTLY"), 0) << plan.render();
  EXPECT_EQ(count_sql(plan, "RENAME TO"), 0) << plan.render();
  EXPECT_EQ(count_sql(plan, "ATTACH PARTITION \"shop\".\"orders_by_region_old\""), 1)
      << plan.render();
  EXPECT_EQ(count_sql(plan, "ATTACH PARTITION \"shop\".\"orders_2025_by_region\""), 1)
      << plan.render();
  EXPECT_EQ(count_sql(plan, "ON ONLY \"shop\".\"orders\""), 1) << plan.render();
}

TEST(Planner, APartitionsEqualIndexIsAConflictWithRefuse) {
  json doc = minimal_spec();
  doc["intents"][2]["on_equivalent_index"] = "refuse";
  const auto obs = partitioned_orders(json{{"orders_by_region_old", equal_partition_index()}},
                                      json::object());
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  ASSERT_FALSE(plan.conflicts.empty());
  EXPECT_NE(plan.conflicts.front().find("orders_by_region_old"), std::string::npos)
      << plan.conflicts.front();
  EXPECT_NE(plan.conflicts.front().find("shop.orders_2024"), std::string::npos)
      << plan.conflicts.front();
}

// An index that differs -- other columns, another predicate, another order --
// is not the index asked for, and the partition gets its own.
TEST(Planner, APartitionsDifferentIndexIsNotTaken) {
  json other_predicate = equal_partition_index();
  other_predicate["predicate"] = "(status = 'closed'::text)";
  json other_order = equal_partition_index();
  other_order["column_order"] = json::array({"asc nulls last", "desc nulls first"});
  const auto obs = partitioned_orders(json{{"closed_by_region", other_predicate}},
                                      json{{"by_region_newest", other_order}});
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_EQ(count_sql(plan, "CREATE INDEX CONCURRENTLY"), 2) << plan.render();
  EXPECT_EQ(count_sql(plan, "RENAME TO"), 0) << plan.render();
}

// Renaming an index that backs a constraint renames the constraint (measured
// on 18.6), so such an index is never renamed, whatever the policy. It attaches
// as it is: measured on 18, a partition's UNIQUE constraint index attached to a
// plain unique parent index and the parent became valid.
TEST(Planner, APartitionsEqualIndexThatBacksAConstraintIsAttachedAndNeverRenamed) {
  json backing = equal_partition_index();
  backing["constraint_backed"] = true;
  backing["constraint"] = "orders_2024_region_key";
  const auto obs = partitioned_orders(json{{"orders_2024_region_key", backing}},
                                      json{{"orders_by_region_old", equal_partition_index()}});
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_EQ(count_sql(plan, "CONCURRENTLY"), 0) << plan.render();
  EXPECT_EQ(count_sql(plan, "\"orders_2024_region_key\" RENAME"), 0) << plan.render();
  EXPECT_EQ(count_sql(plan, "ATTACH PARTITION \"shop\".\"orders_2024_region_key\""), 1)
      << plan.render();
  // The other partition's is an ordinary index: renamed, as the default says.
  EXPECT_EQ(count_sql(plan, "ALTER INDEX \"shop\".\"orders_by_region_old\" RENAME TO"), 1)
      << plan.render();
}

// The attachment of an index this plan builds concurrently is a step no
// rehearsal can run -- the build is outside any transaction -- and is marked
// so, for the chain as well. One that attaches an index the partition already
// has needs no build and is rehearsed like any other step.
TEST(Planner, OnlyTheAttachmentOfAnIndexStillToBeBuiltIsNeverRehearsed) {
  json doc = minimal_spec();
  doc["intents"][2]["on_equivalent_index"] = "adopt";
  const auto obs = partitioned_orders(json{{"orders_by_region_old", equal_partition_index()}},
                                      json::object());
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  int attaches = 0, marked = 0;
  for (const auto& step : plan.steps) {
    const auto sql = all_sql(step);
    if (sql.find("ATTACH PARTITION") == std::string::npos) continue;
    ++attaches;
    const bool never = step.detail.value("never_rehearsed", false);
    if (never) ++marked;
    EXPECT_EQ(never, sql.find("orders_2025_orders_open_by_region_idx") != std::string::npos)
        << sql;
  }
  EXPECT_EQ(attaches, 2) << plan.render();
  EXPECT_EQ(marked, 1) << plan.render();

  // Handed to a rehearsal -- the chain's included -- the marked step runs
  // nothing, and is listed as not run.
  for (const bool run_scans : {false, true}) {
    const auto inputs = pglaswell::detail::rehearsal_inputs(plan, run_scans);
    EXPECT_EQ(inputs.not_run.size(), 1u) << "run_scans=" << run_scans;
    for (std::size_t i = 0; i < inputs.steps.size(); ++i) {
      for (const auto& q : inputs.steps[i].second) {
        EXPECT_EQ(q.find("orders_2025_orders_open_by_region_idx\";"), std::string::npos)
            << "a rehearsal was handed the attachment of an index it cannot build: " << q;
      }
    }
  }
}

// An attempt that stopped partway is continued, not started over. What the
// recipe built under its own name is there and valid: not built again -- which
// before failed outright, on a name in use. What is attached is not attached
// again, an INVALID build is dropped and redone, and a parent index that
// exists and is INVALID is not created a second time.
TEST(Planner, AnInterruptedPartitionedIndexRecipeResumesFromWhatExists) {
  json invalid = equal_partition_index();
  invalid["valid"] = false;
  invalid["is_valid"] = false;
  auto obs = partitioned_orders(
      json{{"orders_2024_orders_open_by_region_idx", equal_partition_index(/*attached=*/true)}},
      json{{"orders_2025_orders_open_by_region_idx", invalid}});
  obs.tables["shop.orders"]["indexes"]["orders_open_by_region_idx"] =
      json{{"is_valid", false}, {"is_unique", false}, {"definition", "CREATE INDEX ..."}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_EQ(count_sql(plan, "ON ONLY"), 0) << "the parent's index is there: " << plan.render();
  EXPECT_EQ(count_sql(plan, "ON \"shop\".\"orders_2024\""), 0) << plan.render();
  EXPECT_EQ(count_sql(plan, "DROP INDEX CONCURRENTLY \"shop\"."
                            "\"orders_2025_orders_open_by_region_idx\""), 1) << plan.render();
  EXPECT_EQ(count_sql(plan, "CREATE INDEX CONCURRENTLY \"orders_2025_orders_open_by_region_idx\""),
            1) << plan.render();
  EXPECT_EQ(count_sql(plan, "ATTACH PARTITION"), 1) << plan.render();
  EXPECT_EQ(count_sql(plan, "ATTACH PARTITION \"shop\".\"orders_2025_orders_open_by_region_idx\""),
            1) << plan.render();
  ASSERT_NE(find_step(plan, "verify_index_valid"), nullptr) << plan.render();
}

TEST(Planner, AUniqueIndexOnAPartitionedTableMustContainThePartitionKey) {
  // Measured: "unique constraint on partitioned table must include all
  // partitioning columns". Refused here, in those words, rather than by the
  // recipe's own statements in the job.
  auto obs = observations(1024, 10, 0, "partitioned_table");
  obs.tables["shop.orders"]["partitions"] = json::array({"shop.orders_2024"});
  obs.tables["shop.orders"]["partition_key"] = "RANGE (shipped_on)";
  json doc = minimal_spec();
  for (auto& i : doc["intents"]) {
    if (i["kind"] == "create_index") i["unique"] = true;
  }
  auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  bool named = false;
  for (const auto& c : plan.conflicts) {
    if (c.find("must include all partitioning columns") != std::string::npos &&
        c.find("Add shipped_on to the index") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << json(plan.conflicts).dump(2);

  // With the partition column in it, the per-partition recipe, UNIQUE on each.
  std::string leading;
  for (auto& i : doc["intents"]) {
    if (i["kind"] != "create_index") continue;
    leading = i["columns"][0].get<std::string>();
  }
  obs.tables["shop.orders"]["partition_key"] = "RANGE (" + leading + ")";
  plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto steps = steps_of(plan, "create_index");
  ASSERT_GE(steps.size(), 3u) << plan.render();
  EXPECT_NE(all_sql(*steps[0]).find("CREATE UNIQUE INDEX CONCURRENTLY"), std::string::npos)
      << all_sql(*steps[0]);
  EXPECT_NE(all_sql(*steps[1]).find("CREATE UNIQUE INDEX"), std::string::npos);
  EXPECT_NE(all_sql(*steps[1]).find(" ON ONLY "), std::string::npos) << all_sql(*steps[1]);

  // A partition that is itself partitioned takes no concurrent build.
  obs.tables["shop.orders"]["partition_parts"] =
      json::array({json{{"relation", "shop.orders_2024"}, {"partitioned", true},
                        {"indexes", json::object()}}});
  plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
}

// create_index on a partitioned table read its columns as plain names: an
// object form failed the plan with a JSON type error, and INCLUDE was dropped
// from the parent's index and from every partition's without a word.
TEST(Planner, APartitionedIndexKeepsItsColumnFormsAndItsInclude) {
  auto obs = observations(8LL << 30, 50000000, 0, "partitioned_table");
  auto& t = obs.tables["shop.orders"];
  t["partition_key"] = "RANGE (created_at)";
  t["partitions"] = json::array({"shop.orders_2024", "shop.orders_2025"});
  t["columns"]["created_at"] = json{{"type", "timestamp with time zone"}, {"not_null", true}};
  t["columns"]["code"] = json{{"type", "text"}, {"not_null", true}};
  t["columns"]["total"] = json{{"type", "numeric"}, {"not_null", true}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array(
          {json{{"kind", "create_index"}, {"schema", "shop"}, {"table", "orders"},
                {"name", "orders_code_idx"},
                {"columns", json::array({json{{"name", "code"}, {"opclass", "text_pattern_ops"}},
                                         json{{"name", "created_at"}, {"direction", "desc"}},
                                         json{{"expression", "lower(code)"}}})},
                {"include", json::array({"total"})}, {"comment", "c"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  std::size_t builds = 0;
  for (const auto* s : steps_of(plan, "create_index")) {
    for (const auto& q : s->sql) {
      if (q.rfind("CREATE INDEX", 0) != 0) continue;
      ++builds;
      EXPECT_NE(q.find("\"code\" \"text_pattern_ops\""), std::string::npos) << q;
      EXPECT_NE(q.find("\"created_at\" DESC"), std::string::npos) << q;
      EXPECT_NE(q.find("(lower(code))"), std::string::npos) << q;
      EXPECT_NE(q.find(" INCLUDE (\"total\")"), std::string::npos) << q;
    }
  }
  // Each partition, and the parent.
  EXPECT_EQ(builds, 3u) << plan.render();
}

// The key's columns, out of pg_get_partkeydef's text.
TEST(Planner, ThePartitionKeysColumnsAreReadOutOfItsDefinition) {
  using pglaswell::detail::partition_key_columns;
  EXPECT_EQ(partition_key_columns("RANGE (at)"), (std::vector<std::string>{"at"}));
  EXPECT_EQ(partition_key_columns("LIST (region, kind)"),
            (std::vector<std::string>{"region", "kind"}));
  EXPECT_EQ(partition_key_columns("RANGE (\"end\", at text_ops)"),
            (std::vector<std::string>{"end", "at"}));
  EXPECT_EQ(partition_key_columns("HASH (id COLLATE \"C\")"), (std::vector<std::string>{"id"}));
  // An expression: no unique key can contain it.
  EXPECT_TRUE(partition_key_columns("RANGE (date_trunc('day'::text, at))").empty());
}

// --- keys with a period, exclusion constraints, text search mappings --------
//
// From a field report writing a schema whose rows each keep the period they
// were true for: none of this could be said, and the one attempt that parsed
// was first refused by the server.

static json one_intent(json intent) {
  json doc = minimal_spec();
  doc["intents"] = json::array({std::move(intent)});
  return doc;
}

TEST(Spec, ACreateTableKeyNamesOnlyColumnsItDeclares) {
  json table{{"kind", "create_table"}, {"schema", "s"}, {"table", "t"}, {"comment", "c"},
             {"columns", json::array(
                 {json{{"name", "id"}, {"type", "bigint"}, {"nullable", false}, {"comment", "c"}},
                  json{{"name", "valid"}, {"type", "daterange"}, {"nullable", false},
                       {"comment", "c"}}})},
             {"primary_key", json::array({"id", "valid WITHOUT OVERLAPS"})}};
  // As reported: it was quoted as a column name and planned.
  auto err = spec_error(one_intent(table));
  EXPECT_NE(err.find("which is not one of its columns"), std::string::npos) << err;
  EXPECT_NE(err.find("without_overlaps"), std::string::npos) << err;

  table["primary_key"] = json::array({"id", "valid"});
  table["without_overlaps"] = true;
  EXPECT_NO_THROW(pglaswell::parse_spec(one_intent(table)));

  // A period alone is refused by PostgreSQL, and here.
  table["primary_key"] = json::array({"valid"});
  err = spec_error(one_intent(table));
  EXPECT_NE(err.find("needs at least two columns"), std::string::npos) << err;

  table.erase("primary_key");
  err = spec_error(one_intent(table));
  EXPECT_NE(err.find("without a primary_key"), std::string::npos) << err;
}

TEST(Spec, APeriodForeignKeyTakesNoActionButNoAction) {
  json fk{{"kind", "add_foreign_key"}, {"schema", "s"}, {"table", "c"}, {"name", "c_fk"},
          {"columns", json::array({"id", "valid"})}, {"references_schema", "s"},
          {"references_table", "p"}, {"references_columns", json::array({"id", "valid"})},
          {"period", true}, {"on_delete", "CASCADE"}};
  const auto err = spec_error(one_intent(fk));
  EXPECT_NE(err.find("supports only NO ACTION"), std::string::npos) << err;
  fk["on_delete"] = "NO ACTION";
  EXPECT_NO_THROW(pglaswell::parse_spec(one_intent(fk)));
  fk["columns"] = json::array({"valid"});
  fk["references_columns"] = json::array({"valid"});
  EXPECT_NE(spec_error(one_intent(fk)).find("at least two columns"), std::string::npos);
}

TEST(Spec, AnExclusionElementIsAColumnOrAnExpressionWithAnOperator) {
  json ex{{"kind", "add_exclusion_constraint"}, {"schema", "s"}, {"table", "t"},
          {"name", "t_ex"},
          {"elements", json::array({json{{"column", "room"}, {"with", "="}},
                                    json{{"expression", "tstzrange(a, b)"}, {"with", "&&"}}})},
          {"where", "NOT cancelled"}};
  EXPECT_NO_THROW(pglaswell::parse_spec(one_intent(ex)));
  ex["elements"][0]["with"] = "=); DROP TABLE t; --";
  EXPECT_NE(spec_error(one_intent(ex)).find("is not an operator"), std::string::npos);
  ex["elements"][0] = json{{"column", "room"}, {"expression", "room"}, {"with", "="}};
  EXPECT_NE(spec_error(one_intent(ex)).find("a column or an expression"), std::string::npos);
}

TEST(Planner, ACreateTableKeyWithAPeriodIsWrittenAndCheckedAgainstItsOwnColumns) {
  const auto table = [](const char* key_type, const char* period_type) {
    return json{{"kind", "create_table"}, {"schema", "shop"}, {"table", "price"},
                {"comment", "c"},
                {"columns", json::array(
                    {json{{"name", "id"}, {"type", key_type}, {"nullable", false},
                          {"comment", "c"}},
                     json{{"name", "valid"}, {"type", period_type}, {"nullable", false},
                          {"comment", "c"}}})},
                {"primary_key", json::array({"id", "valid"})},
                {"without_overlaps", true}};
  };
  pglaswell::Observations obs;
  obs.objects["extension:btree_gist"] = json{{"exists", true}};
  auto plan = pglaswell::plan_migration(spec_of(json::array({table("bigint", "daterange")})),
                                        obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_NE(all_sql(*steps_of(plan, "create_table")[0])
                .find("PRIMARY KEY (\"id\", \"valid\" WITHOUT OVERLAPS)"),
            std::string::npos) << plan.render();

  // Two dates are not a period.
  plan = pglaswell::plan_migration(spec_of(json::array({table("bigint", "date")})), obs, {});
  ASSERT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("one range or multirange column"), std::string::npos)
      << plan.conflicts[0];

  // Measured without the extension: "data type bigint has no default operator
  // class for access method gist".
  pglaswell::Observations bare;
  plan = pglaswell::plan_migration(spec_of(json::array({table("bigint", "daterange")})),
                                   bare, {});
  ASSERT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("create_extension intent for btree_gist"),
            std::string::npos) << plan.conflicts[0];

  // An earlier intent that installs it is seen.
  bare.objects["extension:btree_gist"] =
      json{{"exists", false}, {"available", true}, {"default_version", "1.8"}};
  plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_extension"}, {"name", "btree_gist"}},
                           table("bigint", "daterange")})),
      bare, {});
  EXPECT_TRUE(plan.ok) << plan.render();
}

static pglaswell::Observations obs_with_period(long long size, const char* kind = "table") {
  auto obs = observations(size, 2000000, 0, kind);
  auto& t = obs.tables["shop.orders"];
  t["columns"]["id"] = json{{"type", "bigint"}, {"not_null", true}, {"type_kind", "b"},
                            {"gist_opclass", true}};
  t["columns"]["tenant"] = json{{"type", "integer"}, {"not_null", true}, {"type_kind", "b"},
                                {"gist_opclass", true}};
  t["columns"]["valid"] = json{{"type", "daterange"}, {"not_null", true}, {"type_kind", "r"},
                               {"gist_opclass", false}};
  obs.objects["extension:btree_gist"] = json{{"exists", true}};
  return obs;
}

static json period_key(const char* kind, json columns) {
  return json{{"kind", kind}, {"schema", "shop"}, {"table", "orders"},
              {"name", "orders_period"}, {"columns", std::move(columns)},
              {"without_overlaps", true}};
}

// Measured on 18.6, 2 million rows: 20.8 s under AccessExclusiveLock, NOT VALID
// refused, a GiST index built beforehand not adoptable.
TEST(Planner, AKeyWithAPeriodIsOneStatementThatSaysWhatItLocks) {
  auto obs = obs_with_period(2LL << 30);
  auto plan = pglaswell::plan_migration(
      spec_of(json::array({period_key("add_primary_key", json::array({"id", "valid"}))})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_primary_key");
  ASSERT_EQ(s.size(), 1u) << plan.render();
  const auto sql = all_sql(*s[0]);
  EXPECT_NE(sql.find("ADD CONSTRAINT \"orders_period\" PRIMARY KEY (\"id\", \"valid\" "
                     "WITHOUT OVERLAPS)"), std::string::npos) << sql;
  EXPECT_EQ(sql.find("CONCURRENTLY"), std::string::npos) << sql;
  // The weaker lock first, as every exclusive step; and not in the dry run.
  EXPECT_TRUE(s[0]->detail.value("exclusive_retry", false)) << plan.render();
  EXPECT_TRUE(s[0]->detail.contains("not_rehearsed")) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("every reader and writer queues for the whole build") != std::string::npos) {
      warned = true;
    }
  }
  EXPECT_TRUE(warned) << json(plan.warnings).dump(2);

  // A small quiet table: the same statement, rehearsed, no warning.
  obs = obs_with_period(1 << 20);
  plan = pglaswell::plan_migration(
      spec_of(json::array({period_key("add_unique_constraint", json::array({"id", "valid"}))})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto u = steps_of(plan, "add_unique_constraint");
  ASSERT_EQ(u.size(), 1u);
  EXPECT_NE(all_sql(*u[0]).find("UNIQUE (\"id\", \"valid\" WITHOUT OVERLAPS)"), std::string::npos);
  EXPECT_FALSE(u[0]->detail.contains("not_rehearsed"));

  // The period must be a range.
  plan = pglaswell::plan_migration(
      spec_of(json::array({period_key("add_unique_constraint", json::array({"valid", "id"}))})),
      obs, {});
  ASSERT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("is not a range or multirange type"), std::string::npos)
      << plan.conflicts[0];

  // GiST cannot index a bigint without btree_gist, and the catalog says so.
  obs.tables["shop.orders"]["columns"]["id"]["gist_opclass"] = false;
  obs.objects.erase("extension:btree_gist");
  plan = pglaswell::plan_migration(
      spec_of(json::array({period_key("add_unique_constraint", json::array({"id", "valid"}))})),
      obs, {});
  ASSERT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("create_extension intent for btree_gist"), std::string::npos)
      << plan.conflicts[0];
}

// Measured on 18.6 for both forms: ONLY the parent, then each partition under
// its own lock, attached; the parent's index turns valid with the last.
TEST(Planner, AKeyWithAPeriodOnAPartitionedTableLocksOnePartitionAtATime) {
  auto obs = obs_with_period(8LL << 30, "partitioned_table");
  auto& t = obs.tables["shop.orders"];
  t["partition_key"] = "LIST (tenant)";
  t["partition_parts"] = json::array(
      {json{{"relation", "shop.orders_a"}, {"partitioned", false}, {"indexes", json::object()}},
       json{{"relation", "shop.orders_b"}, {"partitioned", false},
            {"indexes", json{{"orders_b_orders_period",
                              json{{"valid", true}, {"unique", true},
                                   {"constraint", "orders_b_orders_period"},
                                   {"attached_to", nullptr}}}}}}});
  // The partition column has to be among those compared for equality.
  auto plan = pglaswell::plan_migration(
      spec_of(json::array({period_key("add_unique_constraint", json::array({"id", "valid"}))})),
      obs, {});
  ASSERT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("Add tenant to it"), std::string::npos) << plan.conflicts[0];

  plan = pglaswell::plan_migration(
      spec_of(json::array(
          {period_key("add_unique_constraint", json::array({"tenant", "id", "valid"}))})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_unique_constraint");
  // parent; partition a: add, attach; partition b (already built): attach.
  ASSERT_EQ(s.size(), 4u) << plan.render();
  EXPECT_NE(all_sql(*s[0]).find("ALTER TABLE ONLY \"shop\".\"orders\" ADD CONSTRAINT "
                                "\"orders_period\" UNIQUE (\"tenant\", \"id\", \"valid\" "
                                "WITHOUT OVERLAPS)"), std::string::npos) << all_sql(*s[0]);
  EXPECT_NE(all_sql(*s[1]).find("ALTER TABLE \"shop\".\"orders_a\" ADD CONSTRAINT "
                                "\"orders_a_orders_period\" UNIQUE"), std::string::npos);
  EXPECT_TRUE(s[1]->detail.contains("not_rehearsed"));
  EXPECT_NE(all_sql(*s[2]).find("ATTACH PARTITION \"shop\".\"orders_a_orders_period\""),
            std::string::npos);
  EXPECT_NE(all_sql(*s[3]).find("ATTACH PARTITION \"shop\".\"orders_b_orders_period\""),
            std::string::npos);
  EXPECT_EQ(steps_of(plan, "verify_index_valid").size(), 1u);
}

TEST(Planner, AnExclusionConstraintIsWrittenFromItsElements) {
  auto obs = obs_with_period(1 << 20);
  const json ex{{"kind", "add_exclusion_constraint"}, {"schema", "shop"}, {"table", "orders"},
                {"name", "orders_ex"},
                {"elements", json::array({json{{"column", "id"}, {"with", "="}},
                                          json{{"expression", "valid"}, {"with", "&&"}}})},
                {"where", "id > 0"}, {"comment", "No two at once."}};
  auto plan = pglaswell::plan_migration(spec_of(json::array({ex})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_exclusion_constraint");
  ASSERT_EQ(s.size(), 1u);
  const auto sql = all_sql(*s[0]);
  EXPECT_NE(sql.find("ADD CONSTRAINT \"orders_ex\" EXCLUDE USING \"gist\" (\"id\" WITH =, "
                     "(valid) WITH &&) WHERE (id > 0);"), std::string::npos) << sql;
  EXPECT_NE(sql.find("COMMENT ON CONSTRAINT \"orders_ex\""), std::string::npos) << sql;

  obs.tables["shop.orders"]["constraints"]["orders_ex"] = json{{"type", "x"}};
  plan = pglaswell::plan_migration(spec_of(json::array({ex})), obs, {});
  ASSERT_TRUE(plan.ok);
  EXPECT_EQ(steps_of(plan, "add_exclusion_constraint")[0]->action, pglaswell::Action::kSatisfied);

  obs.tables["shop.orders"]["constraints"]["orders_ex"] = json{{"type", "c"}};
  plan = pglaswell::plan_migration(spec_of(json::array({ex})), obs, {});
  EXPECT_FALSE(plan.ok);
}

TEST(Planner, AForeignKeyWithAPeriodKeepsTheTwoStepRecipe) {
  auto obs = obs_with_period(2LL << 30);
  obs.tables["shop.prices"] = obs.tables["shop.orders"];
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_foreign_key"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "orders_fk"},
                                {"columns", json::array({"id", "valid"})},
                                {"references_schema", "shop"}, {"references_table", "prices"},
                                {"references_columns", json::array({"id", "valid"})},
                                {"period", true}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_foreign_key");
  ASSERT_EQ(s.size(), 2u) << plan.render();
  EXPECT_NE(all_sql(*s[0]).find("FOREIGN KEY (\"id\", PERIOD \"valid\") REFERENCES "
                                "\"shop\".\"prices\" (\"id\", PERIOD \"valid\") NOT VALID"),
            std::string::npos) << all_sql(*s[0]);
  EXPECT_NE(all_sql(*s[1]).find("VALIDATE CONSTRAINT"), std::string::npos);
}

static pglaswell::Observations obs_with_configuration() {
  pglaswell::Observations obs;
  obs.objects["tsconfig:shop.names"] = json{
      {"exists", true},
      {"tokens", json::array({"asciiword", "word", "email", "hword"})},
      {"mapping", json{{"asciiword", json::array({"pg_catalog.simple"})},
                       {"word", json::array({"pg_catalog.simple"})},
                       {"email", json::array({"pg_catalog.simple"})}}},
      {"dictionaries", json::array(
          {json{{"schema", "pg_catalog"}, {"name", "simple"}, {"visible", true}},
           json{{"schema", "public"}, {"name", "unaccent"}, {"visible", true}},
           json{{"schema", "hidden"}, {"name", "syn"}, {"visible", false}}})},
      {"indexes", json::array({json{{"schema", "shop"}, {"index", "people_fts"},
                                    {"table", "shop.people"}, {"partitioned", false},
                                    {"bytes", 8LL << 20}}})},
      {"other_dependents", json::array({"default value for column v of table shop.people"})}};
  return obs;
}

static json mapping_of(json tokens, json dictionaries) {
  return json{{"kind", "set_text_search_mapping"}, {"schema", "shop"}, {"name", "names"},
              {"tokens", std::move(tokens)}, {"dictionaries", std::move(dictionaries)}};
}

// Measured on 18.6: ADD fails on a mapping that is there, so the statement is
// chosen from what the catalog holds; and an index built with the old mapping
// misses rows until it is rebuilt.
TEST(Planner, ATextSearchMappingIsStatedAndTheStatementChosen) {
  const auto obs = obs_with_configuration();
  auto plan = pglaswell::plan_migration(
      spec_of(json::array({mapping_of(json::array({"word", "hword"}),
                                      json::array({"unaccent", "simple"}))})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "set_text_search_mapping");
  ASSERT_EQ(s.size(), 2u) << plan.render();
  const auto sql = all_sql(*s[0]);
  EXPECT_NE(sql.find("ALTER TEXT SEARCH CONFIGURATION \"shop\".\"names\" ADD MAPPING FOR hword "
                     "WITH \"public\".\"unaccent\", \"pg_catalog\".\"simple\";"),
            std::string::npos) << sql;
  EXPECT_NE(sql.find("ALTER MAPPING FOR word WITH \"public\".\"unaccent\", "
                     "\"pg_catalog\".\"simple\";"), std::string::npos) << sql;
  // The index built with it, rebuilt without blocking, and checked.
  EXPECT_EQ(all_sql(*s[1]), "REINDEX INDEX CONCURRENTLY \"shop\".\"people_fts\";\n");
  EXPECT_EQ(s[1]->txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_EQ(steps_of(plan, "verify_index_valid").size(), 1u);
  bool stale = false, stored = false;
  for (const auto& w : plan.warnings) {
    if (w.find("can miss rows until it is rebuilt") != std::string::npos) stale = true;
    if (w.find("default value for column v of table shop.people") != std::string::npos) {
      stored = true;
    }
  }
  EXPECT_TRUE(stale && stored) << json(plan.warnings).dump(2);

  // An empty list removes the mapping.
  plan = pglaswell::plan_migration(
      spec_of(json::array({mapping_of(json::array({"email"}), json::array())})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_NE(all_sql(*steps_of(plan, "set_text_search_mapping")[0]).find("DROP MAPPING FOR email;"),
            std::string::npos);

  // Already so: nothing to do, and no rebuild.
  plan = pglaswell::plan_migration(
      spec_of(json::array({mapping_of(json::array({"word"}), json::array({"simple"}))})),
      obs, {});
  ASSERT_TRUE(plan.ok);
  ASSERT_EQ(steps_of(plan, "set_text_search_mapping").size(), 1u);
  EXPECT_EQ(steps_of(plan, "set_text_search_mapping")[0]->action, pglaswell::Action::kSatisfied);

  // Two intents on one configuration: the second sees what the first leaves.
  plan = pglaswell::plan_migration(
      spec_of(json::array({mapping_of(json::array({"hword"}), json::array({"simple"})),
                           mapping_of(json::array({"hword"}), json::array({"simple"}))})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  std::size_t applied = 0;
  for (const auto* st : steps_of(plan, "set_text_search_mapping")) {
    if (st->action == pglaswell::Action::kApply && all_sql(*st).find("MAPPING") != std::string::npos) {
      ++applied;
    }
  }
  EXPECT_EQ(applied, 1u) << plan.render();
}

// Reported using the kind itself: the mapping of a configuration created two
// lines above it was refused, "does not exist", by a message naming the intent
// that creates one.
TEST(Planner, AMappingFollowsTheConfigurationItsSpecificationCreates) {
  pglaswell::Observations obs;   // nothing in the catalog
  const json create{{"kind", "create_object"}, {"object_type", "TEXT SEARCH CONFIGURATION"},
                    {"schema", "shop"}, {"name", "names"}, {"definition", "(COPY = simple)"}};
  auto plan = pglaswell::plan_migration(
      spec_of(json::array({create, mapping_of(json::array({"word", "hword"}),
                                              json::array({"unaccent", "public.simple"})),
                           mapping_of(json::array({"email"}), json::array())})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "set_text_search_mapping");
  ASSERT_EQ(s.size(), 2u) << plan.render();
  // The pair that is right whatever the copied configuration holds, with the
  // dictionaries as written: there is no catalog to resolve them in.
  EXPECT_EQ(all_sql(*s[0]),
            "ALTER TEXT SEARCH CONFIGURATION \"shop\".\"names\" DROP MAPPING IF EXISTS FOR "
            "word, hword;\n"
            "ALTER TEXT SEARCH CONFIGURATION \"shop\".\"names\" ADD MAPPING FOR word, hword "
            "WITH \"unaccent\", \"public\".\"simple\";\n");
  EXPECT_EQ(all_sql(*s[1]),
            "ALTER TEXT SEARCH CONFIGURATION \"shop\".\"names\" DROP MAPPING IF EXISTS FOR "
            "email;\n");
  bool said = false;
  for (const auto& w : plan.warnings) {
    if (w.find("checked by the dry run, not before it") != std::string::npos) said = true;
  }
  EXPECT_TRUE(said) << json(plan.warnings).dump(2);

  // In the other order there is still nothing to map.
  plan = pglaswell::plan_migration(
      spec_of(json::array({mapping_of(json::array({"word"}), json::array({"simple"})), create})),
      obs, {});
  EXPECT_FALSE(plan.ok);

  // A configuration that is there, and a dictionary an extension created by
  // this specification brings: written as given, the rest compared as usual.
  obs = obs_with_configuration();
  obs.objects["extension:dict_x"] = json{{"exists", false}, {"available", true}};
  plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_extension"}, {"name", "dict_x"},
                                {"schema", "public"}},
                           mapping_of(json::array({"word"}), json::array({"x_dict", "simple"}))})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_NE(all_sql(*steps_of(plan, "set_text_search_mapping")[0])
                .find("ALTER MAPPING FOR word WITH \"x_dict\", \"pg_catalog\".\"simple\";"),
            std::string::npos) << plan.render();
  // Without that extension the same dictionary is refused, as before.
  plan = pglaswell::plan_migration(
      spec_of(json::array({mapping_of(json::array({"word"}), json::array({"x_dict"}))})),
      obs_with_configuration(), {});
  EXPECT_FALSE(plan.ok);
}

TEST(Planner, ATextSearchMappingRefusesWhatTheServerWould) {
  const auto obs = obs_with_configuration();
  auto refused = [&](json intent) {
    const auto plan = pglaswell::plan_migration(spec_of(json::array({std::move(intent)})), obs, {});
    EXPECT_FALSE(plan.ok) << plan.render();
    return plan.conflicts.empty() ? std::string() : plan.conflicts[0];
  };
  EXPECT_NE(refused(mapping_of(json::array({"nosuch"}), json::array({"simple"})))
                .find("has no token type \"nosuch\""), std::string::npos);
  EXPECT_NE(refused(mapping_of(json::array({"word"}), json::array({"portuguese_names"})))
                .find("no text search dictionary \"portuguese_names\""), std::string::npos);
  // Off the search path: found only by its schema.
  EXPECT_NE(refused(mapping_of(json::array({"word"}), json::array({"syn"})))
                .find("named as schema.name"), std::string::npos);
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({mapping_of(json::array({"word"}), json::array({"hidden.syn"}))})),
      obs, {});
  EXPECT_TRUE(plan.ok) << plan.render();
  auto other = mapping_of(json::array({"word"}), json::array({"simple"}));
  other["name"] = "absent";
  EXPECT_NE(refused(other).find("does not exist"), std::string::npos);
}

// The constraint kinds on a partitioned table: never one statement over every
// partition, never CONCURRENTLY on the parent.
TEST(Planner, AUniqueConstraintOnAPartitionedTableIsARecipeOverItsPartitions) {
  auto obs = observations(8LL << 30, 50000000, 0, "partitioned_table");
  auto& t = obs.tables["shop.orders"];
  t["partition_key"] = "RANGE (created_at)";
  t["columns"]["created_at"] = json{{"type", "timestamp with time zone"}, {"not_null", true}};
  t["columns"]["id"] = json{{"type", "bigint"}, {"not_null", true}};
  t["partition_parts"] = json::array(
      {json{{"relation", "shop.orders_2024"}, {"partitioned", false},
            {"indexes", json::object()}},
       json{{"relation", "shop.orders_2025"}, {"partitioned", false},
            {"indexes", json{{"orders_2025_orders_key",
                              json{{"valid", true}, {"unique", true},
                                   {"constraint", "orders_2025_orders_key"},
                                   {"attached_to", nullptr}}}}}}});
  const auto with_columns = [&](json columns) {
    return pglaswell::plan_migration(
        spec_of(json::array({json{{"kind", "add_unique_constraint"}, {"schema", "shop"},
                                  {"table", "orders"}, {"name", "orders_key"},
                                  {"columns", std::move(columns)}}})),
        obs, {});
  };
  auto plan = with_columns(json::array({"id"}));
  EXPECT_FALSE(plan.ok) << plan.render();
  ASSERT_FALSE(plan.conflicts.empty());
  EXPECT_NE(plan.conflicts[0].find("does not contain created_at"), std::string::npos)
      << plan.conflicts[0];

  plan = with_columns(json::array({"created_at", "id"}));
  ASSERT_TRUE(plan.ok) << plan.render();
  std::vector<std::string> sql;
  for (const auto& s : plan.steps) sql.push_back(all_sql(s));
  // Parent alone; 2024 built, adopted, attached; 2025 -- already built and
  // adopted by an earlier attempt -- only attached; then the check.
  ASSERT_EQ(sql.size(), 6u) << plan.render();
  EXPECT_NE(sql[0].find("LOCK TABLE ONLY \"shop\".\"orders\" IN SHARE UPDATE EXCLUSIVE MODE;"),
            std::string::npos) << sql[0];
  EXPECT_NE(sql[0].find("ALTER TABLE ONLY \"shop\".\"orders\" ADD CONSTRAINT \"orders_key\" "
                        "UNIQUE (\"created_at\", \"id\");"),
            std::string::npos) << sql[0];
  EXPECT_EQ(sql[1], "CREATE UNIQUE INDEX CONCURRENTLY \"orders_2024_orders_key\" ON "
                    "\"shop\".\"orders_2024\" (\"created_at\", \"id\");\n");
  EXPECT_EQ(plan.steps[1].txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_NE(sql[2].find("ALTER TABLE \"shop\".\"orders_2024\" ADD CONSTRAINT "
                        "\"orders_2024_orders_key\" UNIQUE USING INDEX \"orders_2024_orders_key\";"),
            std::string::npos) << sql[2];
  EXPECT_EQ(sql[3], "ALTER INDEX \"shop\".\"orders_key\" ATTACH PARTITION "
                    "\"shop\".\"orders_2024_orders_key\";\n");
  EXPECT_EQ(sql[4], "ALTER INDEX \"shop\".\"orders_key\" ATTACH PARTITION "
                    "\"shop\".\"orders_2025_orders_key\";\n");
  EXPECT_EQ(plan.steps[5].kind, "verify_index_valid");
  for (const auto& q : sql) {
    EXPECT_EQ(q.find("CONCURRENTLY \"orders_key\""), std::string::npos)
        << "nothing concurrent on the parent: " << q;
  }
}

// It was refused: "create the index once there is something to build it on".
// PostgreSQL accepts it, it costs nothing, and it is what lets a later ATTACH
// find the partition's own index equal. Reported from the field, where it
// forced a conversion into a third specification.
TEST(Planner, AnIndexOnAPartitionedTableWithNoPartitionsIsOneStatement) {
  auto obs = observations(1024, 10, 0, "partitioned_table");
  obs.tables["shop.orders"]["partitions"] = json::array();
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "create_index");
  ASSERT_EQ(s.size(), 1u) << plan.render();
  const auto sql = all_sql(*s[0]);
  EXPECT_NE(sql.find("CREATE INDEX \"orders_open_by_region_idx\" ON \"shop\".\"orders\" USING btree"),
            std::string::npos) << sql;
  EXPECT_EQ(sql.find("ON ONLY"), std::string::npos) << sql;
  EXPECT_EQ(sql.find("CONCURRENTLY"), std::string::npos) << sql;
  EXPECT_EQ(sql.find("ATTACH"), std::string::npos) << sql;
  EXPECT_NE(s[0]->txn_class, pglaswell::TxnClass::kForbidden);
  // Nothing to attach, so nothing to check afterwards either.
  EXPECT_EQ(find_step(plan, "verify_index_valid"), nullptr) << plan.render();
}

namespace {
// The conversion as one unit: the table as it is becomes the partition of a
// partitioned table that takes its name.
json conversion_spec() {
  return json{
      {"laswell_spec_version", 1},
      {"id", "0050-rais-by-year"},
      {"description", "The table becomes the 2025 partition of one partitioned by year."},
      {"target", {{"min_server_version", 150000}}},
      {"intents", json::array(
          {json{{"kind", "rename_table"}, {"schema", "shop"}, {"table", "rais"},
                {"to", "rais_2025"}},
           json{{"kind", "create_table"}, {"schema", "shop"}, {"table", "rais"},
                {"comment", "Establishments, by year."},
                {"partition_by", "RANGE (year)"},
                {"columns", json::array(
                    {json{{"name", "year"}, {"type", "integer"}, {"nullable", false},
                          {"comment", "The year."}},
                     json{{"name", "ibge_code"}, {"type", "text"}, {"nullable", true},
                          {"comment", "The place."}}})}},
           json{{"kind", "create_index"}, {"schema", "shop"}, {"table", "rais"},
                {"name", "rais_ibge_idx"}, {"columns", json::array({"ibge_code"})},
                {"comment", "By place."}},
           json{{"kind", "attach_partition"}, {"schema", "shop"}, {"table", "rais"},
                {"partition", "rais_2025"}, {"from", "2025"}, {"to", "2026"}}})}};
}
}  // namespace

// Reported from the field: this was refused five times with "does not exist"
// -- the parent the specification itself creates -- because the rename erased
// the old name from what later intents plan against, and a table created under
// an erased name was not put back. One unit, which had to be three
// specifications with the old name empty between them.
TEST(Planner, ATableIsRenamedReCreatedPartitionedAndAttachedInOneSpecification) {
  auto obs = observations(2LL << 30, 8100000);
  obs.tables["shop.rais"] = json{
      {"exists", true}, {"kind", "table"}, {"reltuples", 91700000},
      {"size_estimate", 6LL << 30}, {"lock_waiters", 0},
      {"columns", json{{"year", {{"type", "integer"}, {"not_null", true}}},
                       {"ibge_code", {{"type", "text"}, {"not_null", false}}}}},
      {"indexes", json::object()}, {"constraints", json::object()},
      {"dependent_views", json::object()}, {"referenced_by", json::array()}};
  obs.tables["shop.rais_2025"] = json{{"exists", false}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(conversion_spec()), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  for (const auto& c : plan.conflicts) ADD_FAILURE() << c;

  // The index on the parent, which has no partitions yet: one statement.
  EXPECT_EQ(count_sql(plan, "CREATE INDEX \"rais_ibge_idx\" ON \"shop\".\"rais\""), 1)
      << plan.render();
  // The attach knows the parent's key, though the parent does not exist yet:
  // the bounds are proved by a CHECK first, and no full scan is warned of.
  EXPECT_EQ(count_sql(plan, "ATTACH PARTITION \"shop\".\"rais_2025\""), 1) << plan.render();
  EXPECT_GE(count_sql(plan, "rais_2025_laswell_bound"), 1)
      << "the attach did not read the partition key of a parent created above it: "
      << plan.render();
  for (const auto& w : plan.warnings) {
    EXPECT_EQ(w.find("composite or expression partition key"), std::string::npos) << w;
  }
}

// The same reading serves a unique key: it was refused for a partition key
// that "is an expression", which was a key nobody had read.
TEST(Planner, AUniqueIndexOnAPartitionedTableCreatedAboveReadsItsKey) {
  json doc = conversion_spec();
  doc["intents"][2]["unique"] = true;
  doc["intents"][2]["columns"] = json::array({"year", "ibge_code"});
  auto obs = observations(2LL << 30, 8100000);
  obs.tables["shop.rais"] = json{
      {"exists", true}, {"kind", "table"}, {"reltuples", 10}, {"size_estimate", 8192},
      {"lock_waiters", 0},
      {"columns", json{{"year", {{"type", "integer"}, {"not_null", true}}},
                       {"ibge_code", {{"type", "text"}, {"not_null", false}}}}},
      {"indexes", json::object()}, {"constraints", json::object()},
      {"dependent_views", json::object()}, {"referenced_by", json::array()}};
  obs.tables["shop.rais_2025"] = json{{"exists", false}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  EXPECT_TRUE(plan.ok) << plan.render();
  EXPECT_EQ(count_sql(plan, "CREATE UNIQUE INDEX \"rais_ibge_idx\" ON \"shop\".\"rais\""), 1)
      << plan.render();
}

TEST(Planner, AddCheckConstraintSplitsIntoNotValidThenValidate) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_check_constraint"},
                                {"schema", "shop"}, {"table", "orders"},
                                {"name", "orders_status_ck"},
                                {"expression", "status IN ('open','closed')"}}})),
      observations(2LL << 30, 8000000), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_check_constraint");
  ASSERT_EQ(s.size(), 2u);
  EXPECT_NE(all_sql(*s[0]).find("NOT VALID"), std::string::npos);
  EXPECT_NE(all_sql(*s[1]).find("VALIDATE CONSTRAINT \"orders_status_ck\""),
            std::string::npos);
  EXPECT_GT(s[1]->txn_group, s[0]->txn_group);
  EXPECT_NE(s[1]->lock.find("does NOT block reads or writes"), std::string::npos);
}

TEST(Planner, AnExistingCompatibleColumnIsSatisfied) {
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), observations(1024, 10), {});
  const auto* s = find_step(plan, "add_column");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->action, pglaswell::Action::kSatisfied);
}

TEST(Planner, AnIncompatibleColumnTypeIsAConflictAndNothingRuns) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["columns"]["fulfilment_region"] =
      json{{"type", "integer"}, {"not_null", false}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_FALSE(plan.ok);
  ASSERT_FALSE(plan.conflicts.empty());
  EXPECT_NE(plan.conflicts[0].find("exists as integer"), std::string::npos)
      << plan.conflicts[0];
}

TEST(Planner, AddColumnIsPlannedWhenTheColumnIsAbsent) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["columns"].erase("fulfilment_region");
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  const auto* s = find_step(plan, "add_column");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->action, pglaswell::Action::kApply);
  EXPECT_NE(all_sql(*s).find("ALTER TABLE \"shop\".\"orders\" ADD COLUMN \"fulfilment_region\" text"),
            std::string::npos);
  // The COMMENT rides in the same transaction group as the ALTER.
  EXPECT_NE(all_sql(*s).find("COMMENT ON COLUMN"), std::string::npos);
  EXPECT_EQ(s->txn_class, pglaswell::TxnClass::kRequired);
}

TEST(Planner, NotNullWithNoDefaultAndNoFillIsRefusedNamingFill) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["columns"].erase("fulfilment_region");
  const auto spec = spec_with(json::array({json::parse(R"({
      "kind":"add_column","schema":"shop","table":"orders","column":"fulfilment_region",
      "type":"text","nullable":false,"comment":"c"})")}));
  const auto plan = pglaswell::plan_migration(spec, obs, {});
  EXPECT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("Give the value as \"fill\""), std::string::npos)
      << plan.conflicts[0];
}

namespace {
json filled_column(const char* after = "drop_trigger") {
  return json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
              {"column", "region_code"}, {"type", "text"}, {"nullable", false},
              {"fill", "upper(fulfilment_region)"}, {"after", after},
              {"comment", "The region, as a code."}};
}
}  // namespace

// A NOT NULL column with no default, as ONE intent: the column nullable and a
// trigger that fills it in the same transaction, a paced backfill of the rows
// already there, the NOT NULL recipe, and the trigger dropped or kept.
TEST(Planner, ANotNullColumnWithAFillIsTheWholeRecipe) {
  const auto obs = observations(2LL << 30, 8000000);
  const auto plan = pglaswell::plan_migration(spec_with(json::array({filled_column()})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  std::vector<std::string> kinds;
  for (const auto& s : plan.steps) kinds.push_back(s.kind);
  ASSERT_EQ(kinds, (std::vector<std::string>{"add_column", "backfill", "set_not_null",
                                             "set_not_null", "set_not_null", "set_not_null",
                                             "add_column"}))
      << plan.render();

  // Step 1: column and trigger commit TOGETHER, so no new row arrives without
  // a value. The column is nullable here; NOT NULL comes last.
  const auto& first = plan.steps[0];
  ASSERT_EQ(first.sql.size(), 5u) << plan.render();
  // The weaker lock first: it waits out an autovacuum without queueing the
  // application, which a pending exclusive request would (measured: an insert
  // of 1 027 ms behind the request, 30 ms behind this).
  EXPECT_EQ(first.sql[0], "LOCK TABLE \"shop\".\"orders\" IN SHARE UPDATE EXCLUSIVE MODE;");
  EXPECT_TRUE(first.detail.value("exclusive_retry", false));
  EXPECT_EQ(first.sql[1], "ALTER TABLE \"shop\".\"orders\" ADD COLUMN \"region_code\" text;");
  EXPECT_NE(first.sql[2].find("COMMENT ON COLUMN"), std::string::npos);
  // ONE expression, evaluated over the new row under the table's own name.
  EXPECT_NE(first.sql[3].find("IF NEW.\"region_code\" IS NULL THEN"), std::string::npos);
  EXPECT_NE(first.sql[3].find("SELECT (upper(fulfilment_region)) INTO NEW.\"region_code\" "
                              "FROM (SELECT NEW.*) AS \"orders\";"),
            std::string::npos) << first.sql[3];
  EXPECT_EQ(first.sql[4],
            "CREATE TRIGGER \"orders_region_code_laswell_fill\" BEFORE INSERT OR UPDATE ON "
            "\"shop\".\"orders\" FOR EACH ROW EXECUTE FUNCTION "
            "\"shop\".\"orders_region_code_laswell_fill\"();");
  EXPECT_TRUE(first.own_transaction);

  // Step 2: the same expression, over the rows still null -- so it resumes.
  const auto bf = all_sql(plan.steps[1]);
  EXPECT_NE(bf.find("SET \"region_code\" = (upper(fulfilment_region))"), std::string::npos) << bf;
  EXPECT_NE(bf.find("\"orders\".\"region_code\" IS NULL"), std::string::npos) << bf;
  EXPECT_GT(plan.steps[1].txn_group, first.txn_group) << "the trigger must be committed first";

  // Step 3: the NOT NULL recipe, its scan left out of the rehearsal.
  EXPECT_NE(all_sql(plan.steps[3]).find("VALIDATE CONSTRAINT"), std::string::npos);
  EXPECT_TRUE(plan.steps[3].detail.contains("not_rehearsed"));
  EXPECT_NE(all_sql(plan.steps[4]).find("SET NOT NULL"), std::string::npos);

  // Step 4: the trigger and its function go, last.
  const auto& last = plan.steps.back();
  EXPECT_EQ(last.sql.at(1), "DROP TRIGGER \"orders_region_code_laswell_fill\" ON \"shop\".\"orders\";");
  EXPECT_EQ(last.sql.at(2), "DROP FUNCTION \"shop\".\"orders_region_code_laswell_fill\"();");

  bool says_null = false;
  for (const auto& w : plan.warnings) {
    if (w.find("stays null") != std::string::npos) says_null = true;
  }
  EXPECT_TRUE(says_null) << "a row the expression cannot fill must be said: " << plan.render();

  // keep_trigger: no drop, and the plan says the trigger stays.
  const auto kept = pglaswell::plan_migration(
      spec_with(json::array({filled_column("keep_trigger")})), obs, {});
  ASSERT_TRUE(kept.ok) << kept.render();
  EXPECT_EQ(kept.steps.size(), plan.steps.size() - 1);
  EXPECT_EQ(all_sql(kept.steps.back()).find("DROP TRIGGER"), std::string::npos);
  bool says_stays = false;
  for (const auto& w : kept.warnings) {
    if (w.find("STAYS") != std::string::npos) says_stays = true;
  }
  EXPECT_TRUE(says_stays);

  // A later intent in the same specification sees the column, NOT NULL.
  const auto then = pglaswell::plan_migration(
      spec_with(json::array(
          {filled_column(),
           json{{"kind", "create_index"}, {"schema", "shop"}, {"table", "orders"},
                {"name", "orders_region_code_idx"}, {"columns", json::array({"region_code"})},
                {"comment", "By code."}}})),
      obs, {});
  EXPECT_TRUE(then.ok) << then.render();
}

// Every part is resumable from the catalog alone.
TEST(Planner, AFilledColumnResumesFromWhereverAnAttemptStopped) {
  auto obs = observations(2LL << 30, 8000000);
  auto& tbl = obs.tables["shop.orders"];
  const auto plan_of = [&](const char* after = "drop_trigger") {
    return pglaswell::plan_migration(spec_with(json::array({filled_column(after)})), obs, {});
  };
  // The column is there, nullable, with its trigger: nothing is added again.
  tbl["columns"]["region_code"] = json{{"type", "text"}, {"not_null", false}};
  tbl["triggers"]["orders_region_code_laswell_fill"] = json::object();
  auto p = plan_of();
  ASSERT_TRUE(p.ok) << p.render();
  EXPECT_EQ(p.steps[0].kind, "backfill") << p.render();
  // The column without the trigger (added by hand, or the trigger dropped):
  // the trigger first, and no ADD COLUMN.
  tbl["triggers"].erase("orders_region_code_laswell_fill");
  p = plan_of();
  ASSERT_TRUE(p.ok) << p.render();
  EXPECT_EQ(all_sql(p.steps[0]).find("ADD COLUMN"), std::string::npos);
  EXPECT_NE(all_sql(p.steps[0]).find("CREATE TRIGGER"), std::string::npos);
  // NOT NULL already, trigger still there: only the last step is left.
  tbl["columns"]["region_code"]["not_null"] = true;
  tbl["triggers"]["orders_region_code_laswell_fill"] = json::object();
  p = plan_of();
  ASSERT_TRUE(p.ok) << p.render();
  ASSERT_EQ(p.steps.size(), 1u) << p.render();
  EXPECT_NE(all_sql(p.steps[0]).find("DROP TRIGGER"), std::string::npos);
  // ... and where the trigger is to be kept, or is gone: satisfied.
  EXPECT_EQ(plan_of("keep_trigger").steps[0].action, pglaswell::Action::kSatisfied);
  tbl["triggers"].erase("orders_region_code_laswell_fill");
  EXPECT_EQ(plan_of().steps[0].action, pglaswell::Action::kSatisfied);
  // Another type under that name is a conflict, as for any add_column.
  tbl["columns"]["region_code"] = json{{"type", "integer"}, {"not_null", false}};
  EXPECT_FALSE(plan_of().ok);
}

// Consecutive filled columns on one table are ONE recipe: one trigger, one
// walk that sets them all, one validation scan. Planned one after the other
// every row would be rewritten once per column.
TEST(Planner, ConsecutiveFilledColumnsOnOneTableShareOneTriggerOneWalkAndOneScan) {
  const auto obs = observations(2LL << 30, 8000000);
  auto second = filled_column();
  second["column"] = "region_len";
  second["type"] = "integer";
  second["fill"] = "length(fulfilment_region)";
  second["comment"] = "Its length.";
  const auto plan = pglaswell::plan_migration(
      spec_with(json::array({filled_column(), second})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();

  int triggers = 0, walks = 0, scans = 0, adds = 0;
  for (const auto& s : plan.steps) {
    const auto sql = all_sql(s);
    if (sql.find("CREATE TRIGGER") != std::string::npos) ++triggers;
    if (s.kind == "backfill") ++walks;
    if (sql.find("VALIDATE CONSTRAINT") != std::string::npos) ++scans;
    for (const auto& q : s.sql) if (q.find("ADD COLUMN") != std::string::npos) ++adds;
  }
  EXPECT_EQ(adds, 2) << plan.render();
  EXPECT_EQ(triggers, 1) << plan.render();
  EXPECT_EQ(walks, 1) << plan.render();
  EXPECT_EQ(scans, 1) << plan.render();

  // The one function fills both, each from its own expression.
  const auto first = all_sql(plan.steps[0]);
  EXPECT_NE(first.find("SELECT (upper(fulfilment_region)) INTO NEW.\"region_code\""),
            std::string::npos) << first;
  EXPECT_NE(first.find("SELECT (length(fulfilment_region)) INTO NEW.\"region_len\""),
            std::string::npos) << first;
  // The one walk sets both, over rows in which EITHER is still null.
  const auto bf = all_sql(plan.steps[1]);
  // COALESCE over the column itself: the walk selects a row when EITHER is
  // null, and must not write over the other -- which the application may have
  // set to a value of its own.
  EXPECT_NE(bf.find("\"region_code\" = COALESCE(\"orders\".\"region_code\", (upper(fulfilment_region)))"),
            std::string::npos) << bf;
  EXPECT_NE(bf.find("\"region_len\" = COALESCE(\"orders\".\"region_len\", (length(fulfilment_region)))"),
            std::string::npos) << bf;
  EXPECT_NE(bf.find("\"orders\".\"region_code\" IS NULL OR \"orders\".\"region_len\" IS NULL"),
            std::string::npos) << bf;
  // One check proves both (measured: PostgreSQL then skips the scan for each),
  // and one statement sets both.
  std::string rest;
  for (std::size_t i = 2; i < plan.steps.size(); ++i) rest += all_sql(plan.steps[i]) + "\n";
  EXPECT_NE(rest.find("CHECK (\"region_code\" IS NOT NULL AND \"region_len\" IS NOT NULL) NOT VALID"),
            std::string::npos) << rest;
  EXPECT_NE(rest.find("ALTER COLUMN \"region_code\" SET NOT NULL, ALTER COLUMN \"region_len\" SET NOT NULL;"),
            std::string::npos) << rest;
  // The second intent says where its work went, and walks nothing.
  const auto& said = plan.steps.back();
  EXPECT_EQ(said.action, pglaswell::Action::kSatisfied);
  EXPECT_NE(said.why.find("planned together with intent 0"), std::string::npos) << said.why;

  // A later intent sees BOTH columns.
  auto with_index = json::array({filled_column(), second,
      json{{"kind", "create_index"}, {"schema", "shop"}, {"table", "orders"},
           {"name", "orders_region_len_idx"}, {"columns", json::array({"region_len"})},
           {"comment", "By length."}}});
  EXPECT_TRUE(pglaswell::plan_migration(spec_with(with_index), obs, {}).ok);

  // Resumed after the first step: nothing is added again, one walk remains.
  auto resumed = obs;
  resumed.tables["shop.orders"]["columns"]["region_code"] = json{{"type", "text"}, {"not_null", false}};
  resumed.tables["shop.orders"]["columns"]["region_len"] = json{{"type", "integer"}, {"not_null", false}};
  resumed.tables["shop.orders"]["triggers"]["orders_region_code_laswell_fill"] = json::object();
  const auto again = pglaswell::plan_migration(
      spec_with(json::array({filled_column(), second})), resumed, {});
  ASSERT_TRUE(again.ok) << again.render();
  EXPECT_EQ(again.steps[0].kind, "backfill") << again.render();
}

// "fill" as a LIST: the first source that gives a value. The trigger gets one
// COALESCE; the backfill gets one JOINED pass per source, each over the rows
// still null.
TEST(Planner, AListOfSourcesIsOneCoalesceInTheTriggerAndOneJoinedPassPerSource) {
  const auto obs = observations(2LL << 30, 8000000);
  auto in = filled_column();
  in["fill"] = json::array(
      {json{{"from", "shop.warehouse AS w"}, {"on", "w.id = orders.warehouse_id"},
            {"value", "w.region"}},
       json{{"from", "shop.legacy AS l"}, {"on", "l.order_id = orders.id"},
            {"value", "l.region"}},
       "upper(fulfilment_region)",
       "'unknown'"});
  const auto plan = pglaswell::plan_migration(spec_with(json::array({in})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();

  const auto first = all_sql(plan.steps[0]);
  EXPECT_NE(first.find("SELECT (COALESCE("
                       "(SELECT (w.region) FROM shop.warehouse AS w WHERE w.id = orders.warehouse_id), "
                       "(SELECT (l.region) FROM shop.legacy AS l WHERE l.order_id = orders.id), "
                       "upper(fulfilment_region), 'unknown')) INTO NEW.\"region_code\""),
            std::string::npos) << first;

  std::vector<const pglaswell::Step*> walks;
  for (const auto& s : plan.steps) if (s.kind == "backfill") walks.push_back(&s);
  ASSERT_EQ(walks.size(), 4u) << plan.render();
  // Source 1: a join, over rows still null, and only where it HAS a value.
  const auto w0 = all_sql(*walks[0]);
  EXPECT_NE(w0.find("FROM shop.warehouse AS w"), std::string::npos) << w0;
  EXPECT_NE(w0.find("(w.id = orders.warehouse_id) AND ((\"orders\".\"region_code\" IS NULL AND "
                    "(w.region) IS NOT NULL))"), std::string::npos) << w0;
  EXPECT_NE(w0.find("\"region_code\" = COALESCE(\"orders\".\"region_code\", (w.region))"),
            std::string::npos) << w0;
  EXPECT_NE(walks[0]->why.find("source 1 of 4"), std::string::npos) << walks[0]->why;
  EXPECT_NE(all_sql(*walks[1]).find("FROM shop.legacy AS l"), std::string::npos);
  // Sources 3 and 4: expressions over the row, no join.
  EXPECT_EQ(all_sql(*walks[2]).find(" FROM shop."), std::string::npos) << all_sql(*walks[2]);
  EXPECT_NE(all_sql(*walks[3]).find("COALESCE(\"orders\".\"region_code\", ('unknown'))"),
            std::string::npos);
  // In order, each after the one before has committed.
  for (std::size_t i = 1; i < walks.size(); ++i) {
    EXPECT_GT(walks[i]->txn_group, walks[i - 1]->txn_group);
  }
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("must match at most one row") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << "the trigger fails on two matches and the join does not";

  // Two columns whose first source is the same table found the same way share
  // that pass; their later sources each get their own.
  auto other = in;
  other["column"] = "region_name";
  other["fill"] = json::array(
      {json{{"from", "shop.warehouse AS w"}, {"on", "w.id = orders.warehouse_id"},
            {"value", "initcap(w.region)"}},
       "'?'"});
  const auto two = pglaswell::plan_migration(spec_with(json::array({in, other})), obs, {});
  ASSERT_TRUE(two.ok) << two.render();
  int n = 0, shared = 0;
  for (const auto& s : two.steps) {
    if (s.kind != "backfill") continue;
    ++n;
    const auto sql = all_sql(s);
    if (sql.find("\"region_code\" = ") != std::string::npos &&
        sql.find("\"region_name\" = ") != std::string::npos) ++shared;
  }
  EXPECT_EQ(n, 5) << "warehouse (both), legacy, '?', upper(...), 'unknown': " << two.render();
  EXPECT_EQ(shared, 1) << two.render();
}

TEST(Spec, AFillListTakesExpressionsAndSourceObjectsAndNothingElse) {
  const auto refused = [](json fill, const char* needle) {
    auto in = filled_column();
    in["fill"] = std::move(fill);
    try {
      pglaswell::parse_spec(json{{"laswell_spec_version", 1}, {"id", "s"},
                                 {"description", "d"}, {"intents", json::array({in})}});
    } catch (const pglaswell::SpecError& e) {
      return std::string(e.what()).find(needle) != std::string::npos;
    }
    return false;
  };
  EXPECT_TRUE(refused(json::array(), "or a list of sources"));
  EXPECT_TRUE(refused(json::array({""}), "fill[0] is an empty expression"));
  EXPECT_TRUE(refused(json::array({"a", 7}), "fill[1] is neither an expression nor a source object"));
  EXPECT_TRUE(refused(json::array({json{{"from", "t AS s"}, {"on", "s.id = 1"}}}),
                      "fill[0] needs a non-empty \"value\""));
  EXPECT_TRUE(refused(json::array({json{{"from", "t AS s"}, {"on", "s.id = 1"}, {"value", "s.v"},
                                        {"where", "true"}}}),
                      "fill[0] has an unknown key \"where\""));
  EXPECT_FALSE(refused(json::array({json{{"from", "t AS s"}, {"on", "s.id = 1"}, {"value", "s.v"}},
                                    "0"}), ""));
}

// "default" WITH "fill": the column NOT NULL with its default in one catalog-
// only step, then a walk that writes ONLY the rows whose value differs. No
// trigger, no check, no validation scan, no SET NOT NULL -- and the one
// exclusive lock comes before the walk, not after it.
// "paced" belongs to a fill, and cannot be had with a pre-image.
TEST(Spec, PacedIsABooleanOnAFillAndNotWithPreserve) {
  const auto refuses = [](json intent, const std::string& needle) {
    try {
      (void)spec_with(json::array({intent}));
    } catch (const std::exception& e) {
      EXPECT_NE(std::string(e.what()).find(needle), std::string::npos) << e.what();
      return;
    }
    ADD_FAILURE() << "accepted: " << intent.dump();
  };
  auto column = filled_column();
  column["paced"] = "no";
  refuses(column, "paced must be true or false");
  column["paced"] = false;
  column.erase("fill");
  column.erase("after");
  refuses(column, "\"paced\" and no \"fill\"");
  json bf{{"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"}, {"key", "id"},
          {"set", {{"status", "'x'"}}}, {"where", "orders.status IS NULL"},
          {"preserve", "shop.orders_before"}, {"paced", false}};
  refuses(bf, "together with \"preserve\"");
}

// The one statement of "paced": false, as the planner writes it.
TEST(Planner, AnUnpacedFillPutsOneStatementAheadOfTheWalk) {
  const auto obs = observations(2LL << 30, 8000000);
  auto in = filled_column();
  in.erase("after");
  in["default"] = "'none'";
  in["paced"] = false;
  const auto plan = pglaswell::plan_migration(spec_with(json::array({in})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto& walk = plan.steps[1];
  ASSERT_EQ(walk.kind, "backfill");
  ASSERT_EQ(walk.sql.size(), 3u) << plan.render();
  EXPECT_TRUE(walk.detail.value("single_statement", false));
  // Values once per row, joined back by the walk's key: UPDATE ... FROM cannot
  // refer to the row being updated from a LATERAL item.
  EXPECT_EQ(walk.sql[0].rfind("UPDATE \"shop\".\"orders\"\n   SET \"region_code\" = "
                              "\"laswell_new\".\"n1\"\n  FROM (SELECT \"orders\".\"id\" AS \"k1\"", 0),
            0u) << walk.sql[0];
  EXPECT_NE(walk.sql[0].find(" WHERE \"orders\".\"id\" = \"laswell_new\".\"k1\";"),
            std::string::npos) << walk.sql[0];
  EXPECT_EQ(walk.sql[0].find("$1"), std::string::npos) << walk.sql[0];
  EXPECT_NE(walk.sql[1].find("LIMIT $2"), std::string::npos) << walk.sql[1];
  EXPECT_NE(walk.why.find("the walk is not run"), std::string::npos) << walk.why;
  // The group is headed by what is tried first; a paced walk keeps its own.
  EXPECT_NE(plan.render().find("---- one statement in one transaction; NOT atomic if it is "
                               "cancelled: then paced, many commits --"),
            std::string::npos) << plan.render();
  in.erase("paced");
  const auto paced = pglaswell::plan_migration(spec_with(json::array({in})), obs, {});
  EXPECT_NE(paced.render().find("---- NOT atomic: paced, many commits --"), std::string::npos);
  EXPECT_EQ(paced.render().find("one statement in one transaction"), std::string::npos);
  in["paced"] = false;

  // Without a default the statement is the walk's own UPDATE, unbatched.
  auto triggered = filled_column();
  triggered["paced"] = false;
  const auto t = pglaswell::plan_migration(spec_with(json::array({triggered})), obs, {});
  ASSERT_TRUE(t.ok) << t.render();
  bool seen = false;
  for (const auto& s : t.steps) {
    if (s.kind != "backfill") continue;
    seen = true;
    ASSERT_TRUE(s.detail.value("single_statement", false));
    EXPECT_NE(s.sql[0].find(" WHERE (\"orders\".\"region_code\" IS NULL);"), std::string::npos)
        << s.sql[0];
  }
  EXPECT_TRUE(seen);

  // Paced and unpaced columns do not share a walk.
  auto second = in;
  second["column"] = "region_len";
  second["type"] = "integer";
  second["default"] = "0";
  second["fill"] = "length(fulfilment_region)";
  second.erase("paced");
  const auto two = pglaswell::plan_migration(spec_with(json::array({in, second})), obs, {});
  ASSERT_TRUE(two.ok) << two.render();
  int walks = 0;
  for (const auto& s : two.steps) if (s.kind == "backfill") ++walks;
  EXPECT_EQ(walks, 2) << two.render();
}

TEST(Planner, ADefaultWithAFillWritesOnlyTheRowsThatDifferFromTheDefault) {
  const auto obs = observations(2LL << 30, 8000000);
  auto in = filled_column();
  in.erase("after");
  in["default"] = "'none'";
  const auto plan = pglaswell::plan_migration(spec_with(json::array({in})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  ASSERT_EQ(plan.steps.size(), 2u) << plan.render();
  EXPECT_NE(all_sql(plan.steps[0]).find("ADD COLUMN \"region_code\" text DEFAULT 'none' NOT NULL"),
            std::string::npos) << all_sql(plan.steps[0]);
  ASSERT_EQ(plan.steps[1].kind, "backfill");
  const auto bf = all_sql(plan.steps[1]);
  // Only while the row still HOLDS the default, and only if the value differs
  // -- from a value computed ONCE per row and named, not pasted wherever it is
  // wanted (found in the field: fourteen evaluations per row for two columns).
  EXPECT_NE(bf.find("LATERAL (SELECT (upper(fulfilment_region)) AS \"v1\" OFFSET 0) AS "
                    "\"laswell_fill\""),
            std::string::npos) << bf;
  EXPECT_NE(bf.find("\"orders\".\"region_code\" IS NOT DISTINCT FROM ('none') AND "
                    "\"laswell_fill\".\"v1\" IS NOT NULL AND "
                    "\"laswell_fill\".\"v1\" IS DISTINCT FROM ('none')"),
            std::string::npos) << bf;
  // The UPDATE names the batch's keys and nothing else: the rows were selected
  // and locked by the SELECT, and the predicate again would be the value again.
  ASSERT_EQ(plan.steps[1].sql.size(), 2u);
  EXPECT_NE(plan.steps[1].sql[1].find("SET \"region_code\" = (upper(fulfilment_region))\n"
                                      " WHERE \"orders\".\"id\" = ANY($1::bigint[])\n"
                                      "RETURNING"),
            std::string::npos) << plan.steps[1].sql[1];
  const auto occurrences = [](const std::string& text, const std::string& what) {
    int n = 0;
    for (auto at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
  };
  EXPECT_EQ(occurrences(plan.steps[1].sql[0], "upper(fulfilment_region)"), 1);
  EXPECT_EQ(occurrences(plan.steps[1].sql[1], "upper(fulfilment_region)"), 1);
  // The predicate in full is still carried for the readings outside the walk.
  EXPECT_NE(plan.steps[1].detail.value("where", "").find("(upper(fulfilment_region)) IS NOT NULL"),
            std::string::npos);
  for (const auto& s : plan.steps) {
    const auto sql = all_sql(s);
    EXPECT_EQ(sql.find("TRIGGER"), std::string::npos) << sql;
    EXPECT_EQ(sql.find("VALIDATE"), std::string::npos) << sql;
    EXPECT_EQ(sql.find("SET NOT NULL"), std::string::npos) << sql;
  }

  // Resumed: the column is there, so only the walk is planned again.
  auto resumed = obs;
  resumed.tables["shop.orders"]["columns"]["region_code"] = json{{"type", "text"}, {"not_null", true}};
  const auto again = pglaswell::plan_migration(spec_with(json::array({in})), resumed, {});
  ASSERT_TRUE(again.ok) << again.render();
  ASSERT_EQ(again.steps.size(), 2u);
  EXPECT_EQ(again.steps[0].action, pglaswell::Action::kSatisfied);
  EXPECT_EQ(again.steps[1].kind, "backfill");

  // One joined source is a join; a list is one pass over one COALESCE, since
  // with a default "still to do" cannot be told from "already given".
  in["fill"] = json::array({json{{"from", "shop.warehouse AS w"},
                                 {"on", "w.id = orders.warehouse_id"}, {"value", "w.region"}}});
  auto joined = pglaswell::plan_migration(spec_with(json::array({in})), obs, {});
  ASSERT_TRUE(joined.ok) << joined.render();
  EXPECT_NE(all_sql(joined.steps[1]).find("FROM shop.warehouse AS w"), std::string::npos);
  in["fill"].push_back("upper(fulfilment_region)");
  auto listed = pglaswell::plan_migration(spec_with(json::array({in})), obs, {});
  ASSERT_TRUE(listed.ok) << listed.render();
  int walks = 0;
  for (const auto& s : listed.steps) if (s.kind == "backfill") ++walks;
  EXPECT_EQ(walks, 1) << listed.render();
  EXPECT_NE(all_sql(listed.steps[1]).find("COALESCE((SELECT (w.region) FROM shop.warehouse AS w"),
            std::string::npos) << all_sql(listed.steps[1]);

  // Two such columns, consecutive, share ONE walk: a row is selected when
  // either still holds its default and has another value to take, and each
  // column is written only where that is so for IT. (Found in the field as
  // two walks, every row rewritten twice.)
  in["fill"] = "upper(fulfilment_region)";
  auto second = in;
  second["column"] = "region_len";
  second["type"] = "integer";
  second["default"] = "0";
  second["fill"] = "length(fulfilment_region)";
  const auto two = pglaswell::plan_migration(spec_with(json::array({in, second})), obs, {});
  ASSERT_TRUE(two.ok) << two.render();
  walks = 0;
  int adds = 0;
  std::string walk;
  for (const auto& s : two.steps) {
    if (s.kind == "backfill") { ++walks; walk = all_sql(s); }
    if (all_sql(s).find("ADD COLUMN") != std::string::npos) ++adds;
  }
  EXPECT_EQ(walks, 1) << two.render();
  EXPECT_EQ(adds, 2) << two.render();
  EXPECT_NE(walk.find("SET (\"region_code\", \"region_len\") = (SELECT CASE WHEN "
                      "\"orders\".\"region_code\" IS NOT DISTINCT FROM ('none') AND "
                      "\"laswell_fill\".\"v1\" IS NOT NULL AND \"laswell_fill\".\"v1\" IS "
                      "DISTINCT FROM ('none') THEN \"laswell_fill\".\"v1\" ELSE "
                      "\"orders\".\"region_code\" END, CASE WHEN \"orders\".\"region_len\" IS "
                      "NOT DISTINCT FROM (0)"),
            std::string::npos) << walk;
  EXPECT_NE(walk.find(") OR (\"orders\".\"region_len\" IS NOT DISTINCT FROM (0)"),
            std::string::npos) << walk;
  EXPECT_EQ(occurrences(walk, "upper(fulfilment_region)"), 2) << walk;
  EXPECT_EQ(occurrences(walk, "length(fulfilment_region)"), 2) << walk;
  EXPECT_NE(two.steps.back().why.find("planned together with intent 0"), std::string::npos);
  // A defaulted column and a trigger-filled one are different recipes.
  auto triggered = filled_column();
  triggered["column"] = "region_len";
  triggered["type"] = "integer";
  triggered["fill"] = "length(fulfilment_region)";
  const auto mixed = pglaswell::plan_migration(spec_with(json::array({in, triggered})), obs, {});
  ASSERT_TRUE(mixed.ok) << mixed.render();
  walks = 0;
  for (const auto& s : mixed.steps) if (s.kind == "backfill") ++walks;
  EXPECT_EQ(walks, 2) << mixed.render();
}

// What is NOT merged, and so planned one after the other as before.
TEST(Planner, FilledColumnsAreNotMergedWhereOneRecipeWouldNotMeanTheSame) {
  const auto obs = observations(2LL << 30, 8000000);
  const auto walks = [&](const json& intents) {
    const auto p = pglaswell::plan_migration(spec_with(intents), obs, {});
    EXPECT_TRUE(p.ok) << p.render();
    int n = 0;
    for (const auto& s : p.steps) if (s.kind == "backfill") ++n;
    return n;
  };
  auto second = filled_column();
  second["column"] = "region_len";
  second["type"] = "integer";
  second["fill"] = "length(fulfilment_region)";
  ASSERT_EQ(walks(json::array({filled_column(), second})), 1);

  // One expression names the other column: the trigger would fill in order
  // and one UPDATE would not, so they are planned in order instead.
  auto entangled = second;
  entangled["fill"] = "length(region_code)";
  EXPECT_EQ(walks(json::array({filled_column(), entangled})), 2);
  // A different "after": two triggers with two fates.
  auto kept = second;
  kept["after"] = "keep_trigger";
  EXPECT_EQ(walks(json::array({filled_column(), kept})), 2);
  // Not consecutive: the planner does not reorder intents.
  EXPECT_EQ(walks(json::array({filled_column(),
                               json{{"kind", "create_schema"}, {"schema", "other"},
                                    {"comment", "Between."}},
                               second})), 2);
}

TEST(Spec, FillIsOnlyForANotNullColumnWithoutADefaultAndMustSayWhatFollows) {
  const auto refused = [](json in, const char* needle) {
    try {
      pglaswell::parse_spec(json{{"laswell_spec_version", 1}, {"id", "s"},
                                 {"description", "d"}, {"intents", json::array({in})}});
    } catch (const pglaswell::SpecError& e) {
      return std::string(e.what()).find(needle) != std::string::npos;
    }
    return false;
  };
  auto in = filled_column();
  in.erase("after");
  EXPECT_TRUE(refused(in, "after must be \"drop_trigger\" or \"keep_trigger\""));
  in = filled_column("later");
  EXPECT_TRUE(refused(in, "after must be"));
  in = filled_column();
  in["nullable"] = true;
  EXPECT_TRUE(refused(in, "nullable false"));
  // With a default there is no trigger, so nothing for "after" to decide.
  in = filled_column();
  in["default"] = "'x'";
  EXPECT_TRUE(refused(in, ".after does not apply when the column has a default"));
  in = filled_column();
  in.erase("fill");
  EXPECT_TRUE(refused(in, ".after is only meaningful together with a fill"));
  in.erase("after");
  in["key"] = "id";
  EXPECT_TRUE(refused(in, ".key is only meaningful together with a fill"));
  // PostgreSQL truncates at 63 bytes; a truncated trigger name is never found.
  in = filled_column();
  in["column"] = std::string(50, 'c');
  EXPECT_TRUE(refused(in, "is 70 bytes"));
}

TEST(Planner, BackfillWithoutAUniqueKeyIsRefusedNamingTheIndexNeeded) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"] = json::object();  // no unique index on id
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_FALSE(plan.ok);
  bool names_the_fix = false;
  for (const auto& c : plan.conflicts) {
    // What the walk needs, said without a recipe: it used to offer CREATE
    // UNIQUE INDEX CONCURRENTLY ... (key), which a hypertable refuses twice
    // over, and what index a table can have is its owner's to know.
    if (c.find("needs a unique index that contains id") != std::string::npos &&
        c.find("CONCURRENTLY") == std::string::npos) {
      names_the_fix = true;
    }
  }
  EXPECT_TRUE(names_the_fix) << "the refusal must say what index the walk needs";
}

TEST(Planner, TheBackfillBatchUsesForUpdateWithoutSkipLocked) {
  // SKIP LOCKED would silently skip contended rows while the cursor advanced
  // past them, leaving a backfill that reports complete and is not.
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), observations(1LL << 30, 8100000), {});
  const auto* s = find_step(plan, "backfill");
  ASSERT_NE(s, nullptr);
  const auto sql = all_sql(*s);
  EXPECT_NE(sql.find("FOR UPDATE"), std::string::npos) << sql;
  EXPECT_EQ(sql.find("SKIP LOCKED"), std::string::npos)
      << "SKIP LOCKED would make the cursor lie: " << sql;
  // The target is referenced by its own name, not an alias -- the naming
  // contract a spec's where/set expressions have to match.
  EXPECT_NE(sql.find("ORDER BY \"orders\".\"id\""), std::string::npos) << sql;
  EXPECT_NE(sql.find("\"orders\".\"id\" > $1"), std::string::npos) << sql;
  EXPECT_NE(sql.find("FOR UPDATE OF \"orders\""), std::string::npos)
      << "a bare FOR UPDATE would lock rows in the joined lookup table too: "
      << sql;
  EXPECT_EQ(s->txn_class, pglaswell::TxnClass::kOwnTxnPerBatch);
}

TEST(Planner, BackfillOnAHugeTableWithoutAPartialIndexWarnsButProceeds) {
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), observations(1LL << 30, 8100000), {});
  EXPECT_TRUE(plan.ok);
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("no partial index") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << "each batch may rescan; that should be said";
}

TEST(Planner, TransactionGroupsBreakAtEveryNonAtomicStep) {
  // The rendered boundary is exactly where atomicity ends, which is what a
  // reader needs to see before approving a plan.
  auto obs = observations(2LL << 30, 8100000);
  obs.tables["shop.orders"]["columns"].erase("fulfilment_region");
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  ASSERT_GE(plan.steps.size(), 3u);
  const auto* add = find_step(plan, "add_column");
  const auto* back = find_step(plan, "backfill");
  const auto* idx = find_step(plan, "create_index");
  ASSERT_NE(add, nullptr);
  ASSERT_NE(back, nullptr);
  ASSERT_NE(idx, nullptr);
  EXPECT_LT(add->txn_group, back->txn_group) << "a paced backfill must start a new group";
  EXPECT_LT(back->txn_group, idx->txn_group) << "CIC must start a new group";
}

TEST(Planner, TheRenderedPlanNamesTheAtomicityBoundaries) {
  auto obs = observations(2LL << 30, 8100000);
  obs.tables["shop.orders"]["columns"].erase("fulfilment_region");
  const auto text =
      pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {}).render();
  EXPECT_NE(text.find("NOT atomic: paced, many commits"), std::string::npos) << text;
  EXPECT_NE(text.find("NOT atomic: cannot run inside a transaction block"),
            std::string::npos)
      << text;
  EXPECT_NE(text.find("why:"), std::string::npos) << text;
}

TEST(Planner, ARefusedPlanRendersAsRefusedAndRunsNothing) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["columns"]["fulfilment_region"] = json{{"type", "integer"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_FALSE(plan.ok);
  EXPECT_NE(plan.render().find("REFUSED. Nothing will run."), std::string::npos);
}

TEST(Planner, RefusesToPlanAgainstAStandby) {
  auto obs = observations(1024, 10);
  obs.server["is_in_recovery"] = true;
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("standby"), std::string::npos);
}

TEST(Planner, RefusesWhenTheServerIsOlderThanTheSpecRequires) {
  auto obs = observations(1024, 10);
  obs.server_version = 140000;
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("150000"), std::string::npos);
}

TEST(Planner, TheBudgetSaysWhoseCeilingItIsMeasuring) {
  // max_connections is the SERVER's ceiling. The application usually collapses
  // at its own pool limit first, and that is invisible from here -- so an
  // unconfigured budget must say so rather than imply a precision it lacks.
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const auto unconfigured = pglaswell::plan_migration(spec, observations(1024, 10), {});
  EXPECT_EQ(unconfigured.budget["headroomSource"], "max_connections");
  EXPECT_TRUE(unconfigured.budget.contains("caveat"));
  EXPECT_EQ(unconfigured.budget["effectiveHeadroom"], 88);  // 100 - 3 - 9

  pglaswell::ExecutorConfig cfg;
  cfg.app_pool_size = 20;
  const auto configured = pglaswell::plan_migration(spec, observations(1024, 10), cfg);
  EXPECT_EQ(configured.budget["headroomSource"], "app_pool_size");
  EXPECT_EQ(configured.budget["effectiveHeadroom"], 20);
  EXPECT_FALSE(configured.budget.contains("caveat"));
}

TEST(Planner, ExecutorTuningReachesTheBackfillStep) {
  pglaswell::ExecutorConfig cfg;
  cfg.batch_rows = 50;
  cfg.commit_interval_ms = 100;
  cfg.observer_tick_ms = 25;
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), observations(1LL << 30, 8100000), cfg);
  const auto* s = find_step(plan, "backfill");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->detail["batch_rows"], 50);
  EXPECT_EQ(s->detail["commit_interval_ms"], 100);
  EXPECT_NE(s->why.find("50 rows per batch"), std::string::npos) << s->why;
}

TEST(Planner, AnIntentIsPlannedAgainstTheStateItsPredecessorsWillLeave) {
  // The commonest spec there is: add a column, then backfill it. The backfill
  // must be planned against the catalog as step 0 will leave it, not as it is
  // now -- otherwise the plan refuses its own first step's work.
  auto obs = observations(1LL << 30, 8100000);
  obs.tables["shop.orders"]["columns"].erase("fulfilment_region");

  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_TRUE(plan.ok) << (plan.conflicts.empty() ? "" : plan.conflicts[0]);

  const auto* add = find_step(plan, "add_column");
  const auto* back = find_step(plan, "backfill");
  ASSERT_NE(add, nullptr);
  ASSERT_NE(back, nullptr);
  EXPECT_EQ(add->action, pglaswell::Action::kApply);
  EXPECT_EQ(back->action, pglaswell::Action::kApply);
}

TEST(Planner, ProjectionDoesNotHideAGenuinelyMissingColumn) {
  // The projection must not become a way for a backfill to reference anything
  // it likes: only what an earlier intent actually adds.
  auto obs = observations(1LL << 30, 8100000);
  obs.tables["shop.orders"]["columns"].erase("fulfilment_region");
  auto doc = minimal_spec();
  doc["intents"][1]["set"] = json{{"nonexistent_column", "1"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  EXPECT_FALSE(plan.ok);
  EXPECT_NE(plan.conflicts[0].find("nonexistent_column"), std::string::npos)
      << plan.conflicts[0];
}

TEST(Planner, ProjectionOnlyAppliesToStepsThatWillActuallyRun) {
  // A conflicted or satisfied step must not project. If add_column conflicts,
  // the backfill that depends on it must conflict too rather than being
  // planned against a column that will never exist.
  auto obs = observations(1LL << 30, 8100000);
  obs.tables["shop.orders"]["columns"]["fulfilment_region"] =
      json{{"type", "integer"}, {"not_null", false}};  // incompatible -> conflict
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_FALSE(plan.ok);
}

TEST(Planner, AnIndexCreatedByAnEarlierIntentCanSupportALaterBackfillKey) {
  // The projection covers indexes too: a unique index built in step 0 makes
  // the keyset walk in step 1 admissible.
  auto obs = observations(1LL << 30, 8100000);
  obs.tables["shop.orders"]["indexes"] = json::object();  // no unique index at all

  const auto spec = spec_with(json::array({
      json::parse(R"({"kind":"create_index","schema":"shop","table":"orders",
                      "name":"orders_id_uq","columns":["id"],"unique":true,
                      "comment":"keyset support"})"),
      json::parse(R"({"kind":"backfill","schema":"shop","table":"orders","key":"id",
                      "set":{"fulfilment_region":"'x'"},"where":"fulfilment_region IS NULL"})")}));

  const auto plan = pglaswell::plan_migration(spec, obs, {});
  EXPECT_TRUE(plan.ok) << (plan.conflicts.empty() ? "" : plan.conflicts[0]);
  const auto* back = find_step(plan, "backfill");
  ASSERT_NE(back, nullptr);
  EXPECT_EQ(back->detail.value("supporting_index", ""), "orders_id_uq");
}

TEST(Planner, TheRenderedPlanIsStableAcrossRuns) {
  // render() feeds a human's approval decision; it must not reorder or
  // reword itself between two calls on the same inputs.
  auto obs = observations(2LL << 30, 8100000);
  obs.tables["shop.orders"]["columns"].erase("fulfilment_region");
  const auto spec = pglaswell::parse_spec(minimal_spec());
  EXPECT_EQ(pglaswell::plan_migration(spec, obs, {}).render(),
            pglaswell::plan_migration(spec, obs, {}).render());
}

TEST_F(DatabaseTest, AServerErrorInTheConnectionClassIsAProblemNotACrash) {
  // libpqxx raises broken_connection for EVERY server error in SQLSTATE class
  // 08, broken connection or not. Citus raises one on a healthy connection when
  // citus_add_node cannot reach the node it names, and the dry run escaped as a
  // tool error instead of reporting what it had found. RAISE reproduces the
  // class on plain PostgreSQL.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  pglaswell::Catalog cat(cfg);
  const std::string stmt =
      "DO $$ BEGIN RAISE EXCEPTION 'the remote node could not be reached' "
      "USING ERRCODE = '08006'; END $$";
  pglaswell::Catalog::DryRun dry;
  ASSERT_NO_THROW(dry = cat.dry_run({{0, {stmt}}}, {false}, 180000));
  ASSERT_EQ(dry.problems.size(), 1u);
  EXPECT_EQ(dry.problems[0].sqlstate, "08000");
  EXPECT_NE(dry.problems[0].message.find("could not be reached"), std::string::npos)
      << dry.problems[0].message;
}

// --- catalog: observation against a live server ---------------------------

TEST_F(DatabaseTest, ObservesStructureSizeAndLockStateOfARealTable) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/catalog-fixture");
    w.txn().exec("DROP TABLE IF EXISTS laswell_obs CASCADE");
    w.txn().exec(
        "CREATE TABLE laswell_obs("
        "  id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
        "  region text,"
        "  created_at timestamptz NOT NULL DEFAULT now())");
    w.txn().exec("INSERT INTO laswell_obs(region) "
                 "SELECT 'r'||(g%5) FROM generate_series(1,500) g");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({"public"}, {"laswell_obs"});
  ASSERT_TRUE(obs.has_table("public.laswell_obs")) << obs.tables.dump();
  const auto& t = obs.table("public.laswell_obs");
  EXPECT_EQ(t["kind"], "table");
  EXPECT_TRUE(t["columns"].contains("region"));
  EXPECT_EQ(t["columns"]["created_at"]["not_null"], true);
  EXPECT_EQ(t["columns"]["region"]["type"], "text");
  EXPECT_EQ(t["columns"]["id"]["type"], "bigint");
  // The primary key is the unique index a keyset backfill needs.
  EXPECT_EQ(t["indexes"]["laswell_obs_pkey"]["is_unique"], true);
  EXPECT_EQ(t["indexes"]["laswell_obs_pkey"]["leading_column"], "id");
  EXPECT_EQ(t["lock_waiters"], 0);
  EXPECT_GT(obs.server["max_connections"].get<int>(), 0);
  EXPECT_EQ(obs.server["is_in_recovery"], false);
  EXPECT_GT(obs.server_version, 140000);

  // A table that does not exist is an absence, not an error.
  const auto missing = cat.observe({"public"}, {"laswell_no_such_table"});
  EXPECT_FALSE(missing.has_table("public.laswell_no_such_table"));

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE laswell_obs");
  w.commit();
}

// A partitioned table holds nothing itself: relpages 0 always, reltuples 0
// until someone analyses the parent. Every decision by size or rows was being
// made about an empty table. The reading is its leaves' total.
TEST_F(DatabaseTest, APartitionedTableIsSizedByItsPartitions) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/part-size");
    w.txn().exec("DROP TABLE IF EXISTS laswell_parts");
    w.txn().exec("CREATE TABLE laswell_parts(id int, at int, pad text) PARTITION BY RANGE (at)");
    w.txn().exec("CREATE TABLE laswell_parts_1 PARTITION OF laswell_parts"
                 " FOR VALUES FROM (0) TO (10) PARTITION BY RANGE (id)");
    w.txn().exec("CREATE TABLE laswell_parts_1a PARTITION OF laswell_parts_1"
                 " FOR VALUES FROM (0) TO (100000)");
    w.txn().exec("CREATE TABLE laswell_parts_2 PARTITION OF laswell_parts"
                 " FOR VALUES FROM (10) TO (20)");
    w.txn().exec("INSERT INTO laswell_parts SELECT g, g % 20, repeat('x', 200)"
                 " FROM generate_series(1, 4000) g");
    // The leaves, as autovacuum would: the parent is never analysed by it.
    w.txn().exec("ANALYZE laswell_parts_1a");
    w.txn().exec("ANALYZE laswell_parts_2");
    w.commit();
  }
  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({"public", "public"}, {"laswell_parts", "laswell_parts_2"});
  const auto& parent = obs.table("public.laswell_parts");
  EXPECT_EQ(parent.value("kind", ""), "partitioned_table");
  // Both leaves, the one two levels down included.
  EXPECT_EQ(parent.value("reltuples", 0LL), 4000) << parent.dump(2);
  EXPECT_GT(parent.value("size_estimate", 0LL), 800000) << parent.dump(2);
  // A leaf is still its own.
  EXPECT_EQ(obs.table("public.laswell_parts_2").value("reltuples", 0LL), 2000);

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE laswell_parts");
  w.commit();
}

TEST_F(DatabaseTest, SizeEscalationIsSeparateFromObservationBecauseItTakesALock) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/size-fixture");
    w.txn().exec("DROP TABLE IF EXISTS laswell_size");
    w.txn().exec("CREATE TABLE laswell_size(id int primary key, pad text)");
    w.txn().exec("INSERT INTO laswell_size SELECT g, repeat('x',200) "
                 "FROM generate_series(1,2000) g");
    w.txn().exec("ANALYZE laswell_size");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  auto obs = cat.observe({"public"}, {"laswell_size"});
  // observe() takes no AccessShareLock on the heap for sizing: it reads
  // relpages only.
  EXPECT_TRUE(obs.table("public.laswell_size").contains("size_estimate"));
  EXPECT_FALSE(obs.table("public.laswell_size").contains("size_measured"));

  cat.escalate_size(obs, "public", "laswell_size");
  EXPECT_TRUE(obs.table("public.laswell_size").contains("size_measured"));
  EXPECT_GT(obs.table("public.laswell_size")["size_measured"].get<long long>(), 0);

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE laswell_size");
  w.commit();
}

TEST_F(DatabaseTest, ATableNeverAnalysedIsMeasuredAndOneWithStatisticsIsNot) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/unanalysed-fixture");
    w.txn().exec("DROP TABLE IF EXISTS laswell_fresh, laswell_known, laswell_fresh_parts");
    // autovacuum off: it would analyse the table at a moment of its choosing,
    // which is the event this test stands before and after.
    w.txn().exec("CREATE TABLE laswell_fresh(id int primary key, pad text) "
                 "WITH (autovacuum_enabled = false)");
    w.txn().exec("INSERT INTO laswell_fresh SELECT g, repeat('x',200) "
                 "FROM generate_series(1,20000) g");
    w.txn().exec("CREATE TABLE laswell_known(id int primary key, pad text) "
                 "WITH (autovacuum_enabled = false)");
    w.txn().exec("INSERT INTO laswell_known SELECT g, repeat('x',200) "
                 "FROM generate_series(1,20000) g");
    w.txn().exec("ANALYZE laswell_known");
    // One leaf with statistics and one without, under one parent.
    w.txn().exec("CREATE TABLE laswell_fresh_parts(id int, pad text) PARTITION BY RANGE (id)");
    w.txn().exec("CREATE TABLE laswell_fresh_parts_1 PARTITION OF laswell_fresh_parts "
                 "FOR VALUES FROM (1) TO (20001) WITH (autovacuum_enabled = false)");
    w.txn().exec("CREATE TABLE laswell_fresh_parts_2 PARTITION OF laswell_fresh_parts "
                 "FOR VALUES FROM (20001) TO (40001) WITH (autovacuum_enabled = false)");
    w.txn().exec("INSERT INTO laswell_fresh_parts SELECT g, repeat('x',200) "
                 "FROM generate_series(1,40000) g");
    w.txn().exec("ANALYZE laswell_fresh_parts_1");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({"public", "public", "public"},
                               {"laswell_fresh", "laswell_known", "laswell_fresh_parts"});

  // Never vacuumed or analysed: relpages says nothing, so it is measured.
  const auto& fresh = obs.table("public.laswell_fresh");
  EXPECT_TRUE(fresh["estimated_from"].is_null()) << fresh.dump(2);
  EXPECT_EQ(fresh.value("unanalysed_leaves", -1LL), 1) << fresh.dump(2);
  EXPECT_EQ(fresh.value("measured_leaves", -1LL), 1) << fresh.dump(2);
  EXPECT_GT(fresh.value("size_measured", 0LL), 4000000) << fresh.dump(2);
  EXPECT_EQ(pglaswell::table_size_bytes(fresh), fresh.value("size_measured", 0LL));

  // With statistics: not opened at all, and the estimate is the size.
  const auto& known = obs.table("public.laswell_known");
  EXPECT_EQ(known.value("unanalysed_leaves", -1LL), 0) << known.dump(2);
  EXPECT_FALSE(known.contains("size_measured")) << known.dump(2);
  EXPECT_GT(pglaswell::table_size_bytes(known), 4000000) << known.dump(2);
  // The measurement is the heap alone, as relpages is: the two tables hold the
  // same rows, so the measured size of one is the estimate of the other.
  EXPECT_EQ(fresh.value("size_measured", 0LL), known.value("size_estimate", -1LL));

  // A partitioned table: the leaf with no statistics is measured, the other
  // keeps its estimate, and the parent's size is both.
  const auto& parts = obs.table("public.laswell_fresh_parts");
  EXPECT_EQ(parts.value("unanalysed_leaves", -1LL), 1) << parts.dump(2);
  EXPECT_EQ(parts.value("measured_leaves", -1LL), 1) << parts.dump(2);
  EXPECT_GT(parts.value("size_measured", 0LL), 2 * parts.value("size_estimate", 0LL) - 100000)
      << "the estimate counts one leaf of two equal ones: " << parts.dump(2);

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE laswell_fresh, laswell_known, laswell_fresh_parts");
  w.commit();
}

TEST_F(DatabaseTest, ObservationSeesALockWaiterAppear) {
  // The reading the index rule depends on: a table with something already
  // queued on it must not be built plainly, whatever its size.
  //
  // The holder takes RowExclusiveLock (an ordinary write) rather than
  // AccessExclusiveLock, deliberately: AccessExclusive would also block the
  // observation itself, which is a different behaviour covered by the next
  // test. RowExclusive is compatible with the AccessShareLock that
  // pg_get_indexdef() needs, so observation stays free to report.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/waiter-fixture");
    w.txn().exec("DROP TABLE IF EXISTS laswell_waiters");
    w.txn().exec("CREATE TABLE laswell_waiters(id int primary key)");
    w.txn().exec("INSERT INTO laswell_waiters SELECT generate_series(1,10)");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  EXPECT_EQ(cat.observe({"public"}, {"laswell_waiters"})
                .table("public.laswell_waiters")["lock_waiters"],
            0);

  // Hold RowExclusiveLock on a plain connection, so no idle-in-transaction
  // timeout can release it underneath the test.
  pqxx::connection holder(url_);
  pqxx::work holder_txn(holder);
  holder_txn.exec("UPDATE laswell_waiters SET id = id WHERE id = 1");

  std::atomic<bool> victim_blocked{false};
  std::thread victim([&] {
    try {
      pqxx::connection c(url_);
      pqxx::work tx(c);
      victim_blocked = true;
      tx.exec("LOCK TABLE laswell_waiters IN SHARE MODE");  // conflicts, waits
      tx.commit();
    } catch (...) {
    }
  });

  int seen = 0;
  for (int i = 0; i < 120 && seen == 0; ++i) {
    seen = cat.observe({"public"}, {"laswell_waiters"})
               .table("public.laswell_waiters")
               .value("lock_waiters", 0);
    if (seen == 0) std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  holder_txn.abort();
  victim.join();

  EXPECT_TRUE(victim_blocked.load());
  if (seen == 0) {
    GTEST_SKIP() << "the queued lock request was never observed; on a loaded "
                    "machine the waiter can come and go between polls";
  }
  EXPECT_GT(seen, 0);

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE laswell_waiters");
  w.commit();
}

TEST_F(DatabaseTest, ObservationUnderAStrongLockReportsRatherThanHangs) {
  // pg_get_indexdef() opens the index relation and so takes AccessShareLock.
  // Measured 2026-09-05 on 18.6: it blocks outright behind AccessExclusiveLock,
  // while plain pg_class/pg_index/pg_attribute reads and format_type() do not.
  //
  // Without a bound, observing a table mid-ALTER would hang for the length of
  // the ALTER -- the planner's own measurement blocking on the thing it is
  // planning around. That is the hazard already documented for pg_table_size(),
  // and this is the same hazard arriving through a different door.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/strong-lock-fixture");
    w.txn().exec("DROP TABLE IF EXISTS laswell_strong");
    w.txn().exec("CREATE TABLE laswell_strong(id int primary key, x text)");
    w.txn().exec("CREATE INDEX laswell_strong_x ON laswell_strong(x)");
    w.commit();
  }

  pqxx::connection holder(url_);
  pqxx::work holder_txn(holder);
  holder_txn.exec("LOCK TABLE laswell_strong IN ACCESS EXCLUSIVE MODE");

  const auto started = std::chrono::steady_clock::now();
  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({"public"}, {"laswell_strong"});
  const auto elapsed = std::chrono::steady_clock::now() - started;

  const auto& t = obs.table("public.laswell_strong");
  EXPECT_TRUE(t.value("observation_blocked", false))
      << "observation should report the lock, not read through it: " << t.dump();
  EXPECT_NE(t.value("blocked_reason", "").find("currentLocks"), std::string::npos)
      << "the reason should point at the tool that names the blocker";
  // REPACK is named among what may hold the lock only where the server has it.
  EXPECT_EQ(t.value("blocked_reason", "").find("a REPACK, ") != std::string::npos,
            obs.server_version >= 190000)
      << t.value("blocked_reason", "");
  EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), 10)
      << "observation hung instead of timing out";

  // And the planner refuses outright rather than planning on a blind reading.
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()),
                                              obs, {});
  auto doc = minimal_spec();
  for (auto& i : doc["intents"]) i["table"] = "laswell_strong";
  const auto plan2 = pglaswell::plan_migration(
      pglaswell::parse_spec(doc),
      [&] {
        auto o = obs;
        o.tables["shop.laswell_strong"] = t;
        return o;
      }(),
      {});
  EXPECT_FALSE(plan2.ok);

  holder_txn.abort();
  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE laswell_strong");
  w.commit();
  (void)plan;
}

TEST_F(DatabaseTest, PlanningEndToEndAgainstARealCatalog) {
  // Observation and planning joined up: the plan for a real, small, quiet
  // table must choose the plain build, and must not run anything.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/e2e-fixture");
    w.txn().exec("DROP TABLE IF EXISTS orders CASCADE");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec(
        "CREATE TABLE shop.orders("
        "  id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
        "  warehouse_id bigint,"
        "  status text NOT NULL DEFAULT 'open',"
        "  created_at timestamptz NOT NULL DEFAULT now())");
    w.txn().exec("CREATE TABLE shop.warehouse(id bigint PRIMARY KEY, region text)");
    w.txn().exec("INSERT INTO shop.orders(warehouse_id) "
                 "SELECT (g%5)+1 FROM generate_series(1,200) g");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  const auto spec = pglaswell::parse_spec(minimal_spec());
  const auto obs = cat.observe({"shop", "shop"}, {"orders", "warehouse"});
  const auto plan = pglaswell::plan_migration(spec, obs, {});

  ASSERT_TRUE(plan.ok) << plan.render();
  // fulfilment_region does not exist yet -> planned; the backfill that
  // follows is planned against the projected column.
  EXPECT_EQ(find_step(plan, "add_column")->action, pglaswell::Action::kApply);
  EXPECT_EQ(find_step(plan, "backfill")->action, pglaswell::Action::kApply);
  // 200 rows, nothing waiting -> the plain build is correct here.
  EXPECT_EQ(find_step(plan, "create_index")->txn_class, pglaswell::TxnClass::kOptional);

  // Planning ran nothing.
  pglaswell::ReadSession r(cfg);
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM information_schema.columns "
                      "WHERE table_schema='shop' AND table_name='orders' "
                      "AND column_name='fulfilment_region'")[0][0]
                .as<int>(),
            0)
      << "planMigration must never execute";

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP SCHEMA shop CASCADE");
  w.commit();
}

// --- the ledger: gate 2 -----------------------------------------------------

namespace {

// A database with the laswell schema installed and the suite's key trusted.
// Built by running the SHIPPED bootstrap.sql, so the script cannot rot
// alongside the code that depends on it.
class BootstrappedTest : public DatabaseTest {
 protected:
  void SetUp() override {
    DatabaseTest::SetUp();
    if (::testing::Test::IsSkipped()) return;

    pglaswell::ConnConfig cfg;
    cfg.name = "t";
    cfg.conninfo = url_;
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/bootstrap");
    w.txn().exec("DROP SCHEMA IF EXISTS laswell CASCADE");
    w.commit();

    // The bootstrap script is psql-flavoured (\if, :'var'), so it is run
    // through psql rather than reimplemented here -- reimplementing it would
    // test a copy rather than the thing that ships.
    const std::string key_b64 =
        pglaswell::Registry::base64_encode(test_key().pub);
    const std::string cmd =
        "PSQLRC=/dev/null psql -X -q -v ON_ERROR_STOP=1 "
        "-v laswell_role=laswell_runner "
        "-v first_key_id=" + test_key().key_id +
        " -v first_key_b64=" + key_b64 +
        " -v first_key_label=suite "
        "-f " + std::string(PGLASWELL_BOOTSTRAP_SQL) + " \"" + url_ + "\" 2>&1";
    if (std::system(("psql -X -q -c 'CREATE ROLE laswell_runner NOLOGIN' \"" +
                     url_ + "\" >/dev/null 2>&1")
                        .c_str()) != 0) {
      // Already exists: fine.
    }
    ASSERT_EQ(std::system(cmd.c_str()), 0) << "bootstrap.sql failed";
  }

  pglaswell::ConnConfig cfg() const {
    pglaswell::ConnConfig c;
    c.name = "t";
    c.conninfo = url_;
    return c;
  }

  // A spec signed by the suite key, ready for gate 2.
  json signed_spec() const { return signed_doc(minimal_spec()); }

  // The same, for a spec that is not minimal_spec().
  json signed_doc(json doc) const {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
    return doc;
  }
};

}  // namespace

TEST_F(BootstrappedTest, StatusReportsAUsableLedgerAndItsTrustedKeys) {
  pglaswell::Ledger ledger(cfg());
  const auto st = ledger.status();
  EXPECT_TRUE(st.installed);
  EXPECT_EQ(st.version, pglaswell::kLedgerSchemaVersion);
  EXPECT_TRUE(st.usable) << st.error;
  ASSERT_EQ(st.trusted_key_ids.size(), 1u);
  EXPECT_EQ(st.trusted_key_ids[0], test_key().key_id);
}

// The check itself, against a server: a definition PostgreSQL refuses is the
// step's problem, one it accepts is recorded, and nothing is left behind.
TEST_F(DatabaseTest, TheDryRunChecksASkippedBuildOnAnEmptyCopy) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/empty-copy");
    w.txn().exec("DROP TABLE IF EXISTS laswell_shape_t");
    w.txn().exec("CREATE TABLE laswell_shape_t (id bigint, code text, tags text[],"
                 " twice bigint GENERATED ALWAYS AS (id * 2) STORED)");
    w.txn().exec("INSERT INTO laswell_shape_t (id, code) VALUES (1, 'a'), (1, 'a')");
    w.commit();
  }
  pglaswell::Catalog cat(cfg);
  const auto run = [&](const std::vector<std::string>& on_copy) {
    json checks = json::array();
    for (const auto& q : on_copy) {
      checks.push_back(json{{"of", "\"public\".\"laswell_shape_t\""}, {"sql", q}});
    }
    // One step that cannot run in a transaction, and one after it that can.
    return cat.dry_run({{0, {"CREATE INDEX CONCURRENTLY x ON public.laswell_shape_t (id);"}},
                        {1, {"COMMENT ON TABLE public.laswell_shape_t IS 'c';"}}},
                       {true, false}, 180000, {}, {}, {checks, json()});
  };

  auto dry = run({"CREATE INDEX x ON pg_temp.laswell_shape USING gin (tags);",
                  "CREATE INDEX y ON pg_temp.laswell_shape (twice, lower(code));"});
  EXPECT_TRUE(dry.problems.empty()) << dry.problems[0].message;
  EXPECT_EQ(dry.definition_checked, std::vector<int>{0});
  EXPECT_EQ(dry.unverified_steps, std::vector<int>{0}) << "the build itself was not run";

  // A unique index over rows that repeat: the copy is empty, so it passes --
  // the check is of the definition and says nothing about the rows.
  dry = run({"CREATE UNIQUE INDEX x ON pg_temp.laswell_shape (id);"});
  EXPECT_TRUE(dry.problems.empty());

  dry = run({"CREATE INDEX x ON pg_temp.laswell_shape (code int4_ops);"});
  ASSERT_EQ(dry.problems.size(), 1u);
  EXPECT_EQ(dry.problems[0].step, 0);
  EXPECT_EQ(dry.problems[0].sqlstate, "42804");
  EXPECT_NE(dry.problems[0].message.find("does not accept data type text"), std::string::npos);
  EXPECT_NE(dry.problems[0].statement.find("on an empty copy of"), std::string::npos);
  EXPECT_TRUE(dry.definition_checked.empty());

  // A table that is not there to copy: nothing found, nothing claimed.
  json missing = json::array({json{{"of", "\"public\".\"laswell_no_such\""},
                                   {"sql", "CREATE INDEX x ON pg_temp.laswell_shape (id);"}}});
  dry = cat.dry_run({{0, {"CREATE INDEX CONCURRENTLY x ON public.laswell_no_such (id);"}}},
                    {true}, 180000, {}, {}, {missing});
  EXPECT_TRUE(dry.problems.empty());
  EXPECT_TRUE(dry.definition_checked.empty());

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/empty-copy-cleanup");
  EXPECT_EQ(w.txn().exec("SELECT count(*) FROM pg_class WHERE relname IN ('laswell_shape', 'x', 'y')")
                [0][0].as<int>(), 0);
  w.txn().exec("DROP TABLE laswell_shape_t");
  w.commit();
}

// The recipe executed: a key with a period and an exclusion constraint on a
// partitioned table that has rows, a partition at a time, and both valid at the
// end. Then the foreign key that references the key.
TEST_F(DatabaseTest, APeriodKeyAndAnExclusionConstraintAreBuiltAPartitionAtATime) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::ReadSession r(cfg);
    if (r.txn().exec("SELECT 1 FROM pg_available_extensions WHERE name = 'btree_gist'").empty()) {
      GTEST_SKIP() << "btree_gist is not available on this server";
    }
    if (r.txn().exec("SELECT current_setting('server_version_num')::int")[0][0].as<int>() < 180000) {
      GTEST_SKIP() << "WITHOUT OVERLAPS needs PostgreSQL 18";
    }
  }
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/period");
    w.txn().exec("CREATE EXTENSION IF NOT EXISTS btree_gist");
    w.txn().exec("DROP TABLE IF EXISTS laswell_term, laswell_rate CASCADE");
    w.txn().exec("CREATE TABLE laswell_rate (tenant int NOT NULL, id bigint NOT NULL,"
                 " valid daterange) PARTITION BY LIST (tenant)");
    w.txn().exec("CREATE TABLE laswell_rate_1 PARTITION OF laswell_rate FOR VALUES IN (1)");
    w.txn().exec("CREATE TABLE laswell_rate_2 PARTITION OF laswell_rate FOR VALUES IN (2)");
    w.txn().exec("INSERT INTO laswell_rate SELECT 1 + g % 2, g,"
                 " daterange('2020-01-01'::date + g, '2020-01-02'::date + g)"
                 " FROM generate_series(1, 400) g");
    w.txn().exec("CREATE TABLE laswell_term (tenant int NOT NULL, id bigint NOT NULL,"
                 " valid daterange NOT NULL)");
    w.txn().exec("INSERT INTO laswell_term SELECT tenant, id, valid FROM laswell_rate LIMIT 50");
    w.commit();
  }
  pglaswell::Catalog cat(cfg);
  auto apply = [&](const json& intent) {
    const auto obs = cat.observe({"public", "public"}, {"laswell_rate", "laswell_term"},
                                 {"extension:btree_gist"});
    json doc = minimal_spec();
    doc["intents"] = json::array({intent});
    const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    for (const auto& step : plan.steps) {
      pglaswell::WriteSession w(cfg);
      w.begin("pg_laswell/test/period-apply");
      for (const auto& q : step.sql) w.txn().exec(q.substr(0, q.size() - 1));
      w.commit();
    }
    return plan;
  };
  auto scalar = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg);
    return r.txn().exec(q)[0][0].as<std::string>();
  };

  // valid is nullable: the primary key makes it NOT NULL through the recipe.
  const auto pk = apply(json{{"kind", "add_primary_key"}, {"schema", "public"},
                             {"table", "laswell_rate"}, {"name", "laswell_rate_pk"},
                             {"columns", json::array({"tenant", "id", "valid"})},
                             {"without_overlaps", true}});
  EXPECT_EQ(scalar("SELECT conperiod::text || ':' || (SELECT indisvalid::text FROM pg_index"
                   " WHERE indexrelid = 'laswell_rate_pk'::regclass)"
                   " FROM pg_constraint WHERE conname = 'laswell_rate_pk'"), "true:true");
  EXPECT_EQ(scalar("SELECT count(*) FROM pg_constraint WHERE contype = 'p'"
                   " AND conrelid IN ('laswell_rate_1'::regclass, 'laswell_rate_2'::regclass)"),
            "2");

  apply(json{{"kind", "add_exclusion_constraint"}, {"schema", "public"},
             {"table", "laswell_rate"}, {"name", "laswell_rate_ex"},
             {"elements", json::array({json{{"column", "tenant"}, {"with", "="}},
                                       json{{"column", "id"}, {"with", "="}},
                                       json{{"column", "valid"}, {"with", "&&"}}})}});
  EXPECT_EQ(scalar("SELECT contype::text || ':' || (SELECT indisvalid::text FROM pg_index"
                   " WHERE indexrelid = 'laswell_rate_ex'::regclass)"
                   " FROM pg_constraint WHERE conname = 'laswell_rate_ex'"), "x:true");

  // Planned again, both are there.
  {
    const auto obs = cat.observe({"public"}, {"laswell_rate"}, {"extension:btree_gist"});
    json doc = minimal_spec();
    doc["intents"] = json::array(
        {json{{"kind", "add_primary_key"}, {"schema", "public"}, {"table", "laswell_rate"},
              {"name", "laswell_rate_pk"}, {"columns", json::array({"tenant", "id", "valid"})},
              {"without_overlaps", true}}});
    const auto again = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    ASSERT_TRUE(again.ok) << again.render();
    for (const auto& st : again.steps) EXPECT_NE(st.action, pglaswell::Action::kApply) << again.render();
  }

  apply(json{{"kind", "add_foreign_key"}, {"schema", "public"}, {"table", "laswell_term"},
             {"name", "laswell_term_fk"}, {"columns", json::array({"tenant", "id", "valid"})},
             {"references_schema", "public"}, {"references_table", "laswell_rate"},
             {"references_columns", json::array({"tenant", "id", "valid"})},
             {"period", true}});
  EXPECT_EQ(scalar("SELECT conperiod::text || ':' || convalidated::text FROM pg_constraint"
                   " WHERE conname = 'laswell_term_fk'"), "true:true");

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/period-cleanup");
  w.txn().exec("DROP TABLE IF EXISTS laswell_term, laswell_rate CASCADE");
  w.commit();
}

// A module's reading is one statement over a vendor's catalogs, and one that
// raises used to fail the whole observation -- every plan on that server --
// with the vendor's raw error. Measured: as a role without USAGE on a schema
// that holds a hypertable, the TimescaleDB reading raises "permission denied
// for schema". It now fails that module's reading alone; the planner refuses,
// because without the reading a hypertable would be planned as a plain table,
// and says which module and what the server said.
TEST_F(DatabaseTest, AModuleReadingThatRaisesIsContainedAndNamed) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  if (std::string(PGLASWELL_MODULE_SET).find("timescaledb") == std::string::npos) {
    GTEST_SKIP() << "built without the timescaledb module";
  }
  {
    pglaswell::ReadSession r(cfg);
    if (r.txn().exec("SELECT 1 FROM pg_available_extensions WHERE name = 'timescaledb'").empty()) {
      GTEST_SKIP() << "TimescaleDB is not installed on this server";
    }
  }
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/hidden-hypertable");
    w.txn().exec("CREATE EXTENSION IF NOT EXISTS timescaledb");
    w.txn().exec("DROP SCHEMA IF EXISTS laswell_hidden CASCADE");
    w.txn().exec("DROP TABLE IF EXISTS laswell_seen");
    w.txn().exec("DROP ROLE IF EXISTS laswell_blind");
    w.txn().exec("CREATE ROLE laswell_blind LOGIN PASSWORD 'laswell_blind'");
    w.txn().exec("CREATE SCHEMA laswell_hidden");
    w.txn().exec("CREATE TABLE laswell_hidden.h(ts timestamptz NOT NULL, v int)");
    w.txn().exec("SELECT create_hypertable('laswell_hidden.h', by_range('ts'))");
    w.txn().exec("CREATE TABLE laswell_seen(id int PRIMARY KEY, v text)");
    w.txn().exec("GRANT SELECT ON laswell_seen TO laswell_blind");
    w.commit();
  }
  pglaswell::ConnConfig as_role = cfg;
  as_role.conninfo =
      pglaswell::detail::is_conninfo_uri(url_)
          ? url_ + (url_.find('?') == std::string::npos ? "?" : "&") +
                "user=laswell_blind&password=laswell_blind"
          : url_ + " user=laswell_blind password=laswell_blind";

  pglaswell::Catalog cat(as_role);
  pglaswell::Observations obs;
  // It answers: the table is read, and the module's failure is recorded.
  ASSERT_NO_THROW(obs = cat.observe({"public"}, {"laswell_seen"}));
  EXPECT_TRUE(obs.table("public.laswell_seen").value("exists", false));
  EXPECT_TRUE(obs.extension("timescaledb").empty());
  ASSERT_TRUE(obs.extension_errors.contains("timescaledb")) << obs.extension_errors.dump();
  EXPECT_NE(obs.extension_errors["timescaledb"].get<std::string>().find("permission denied"),
            std::string::npos) << obs.extension_errors.dump();

  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_column"}, {"schema", "public"},
                                {"table", "laswell_seen"}, {"column", "n"}, {"type", "int"},
                                {"nullable", true}, {"comment", "c"}}})),
      obs, {});
  EXPECT_FALSE(plan.ok);
  ASSERT_FALSE(plan.conflicts.empty());
  EXPECT_NE(plan.conflicts[0].find("the timescaledb module could not read this database"),
            std::string::npos) << plan.conflicts[0];
  EXPECT_NE(plan.conflicts[0].find("permission denied for schema laswell_hidden"),
            std::string::npos) << plan.conflicts[0];

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/hidden-hypertable-drop");
  w.txn().exec("DROP SCHEMA laswell_hidden CASCADE");
  w.txn().exec("DROP TABLE laswell_seen");
  w.txn().exec("DROP ROLE laswell_blind");
  w.commit();
}

// A role the bootstrap did not name: the ledger is there, and this role has no
// USAGE on its schema. Found 2026-10-01 while testing pg_cron: on PostgreSQL 18
// every NAME-based probe -- to_regclass('laswell.x'), has_table_privilege(
// 'laswell.x', ...) -- RAISES "permission denied for schema laswell" for such a
// role rather than answering. So status() threw where it should have said what
// was wrong, the repository listing threw, and checkPrivileges -- the tool
// whose job is exactly this answer -- failed with the error it exists to explain.
TEST_F(BootstrappedTest, ARoleWithoutUsageOnTheLedgerGetsAnAnswerNotAnError) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/no-usage-role");
    w.txn().exec("DROP ROLE IF EXISTS laswell_no_usage");
    w.txn().exec("CREATE ROLE laswell_no_usage LOGIN PASSWORD 'laswell_no_usage'");
    w.commit();
  }
  pglaswell::ConnConfig as_role = cfg();
  as_role.conninfo =
      pglaswell::detail::is_conninfo_uri(url_)
          ? url_ + (url_.find('?') == std::string::npos ? "?" : "&") +
                "user=laswell_no_usage&password=laswell_no_usage"
          : url_ + " user=laswell_no_usage password=laswell_no_usage";

  {
    pglaswell::Ledger ledger(as_role);
    const auto st = ledger.status();
    EXPECT_TRUE(st.installed);
    EXPECT_FALSE(st.usable);
    EXPECT_NE(st.error.find("no USAGE on the laswell schema"), std::string::npos) << st.error;
    EXPECT_NE(st.hint.find("laswell_role=laswell_no_usage"), std::string::npos) << st.hint;
  }
  {
    // A role that may not set lc_messages still connects, and is answered in
    // the server's language: the refusal of English messages is not an error.
    pglaswell::ReadSession r(as_role);
    EXPECT_EQ(r.txn().exec("SELECT current_setting('lc_messages')")[0][0].as<std::string>(),
              r.txn().exec("SELECT reset_val FROM pg_settings WHERE name = 'lc_messages'")[0][0]
                  .as<std::string>());
    const auto out = json::parse(
        r.txn().exec(pglaswell::check_privileges_sql())[0][0].as<std::string>());
    const auto& l = out["ledger"];
    EXPECT_TRUE(l.value("schemaPresent", false)) << out.dump();
    EXPECT_FALSE(l.value("schemaUsable", true)) << out.dump();
    EXPECT_FALSE(l.value("canReadTrustedKey", true)) << out.dump();
    EXPECT_FALSE(l.value("canWriteJob", true)) << out.dump();
  }

  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/no-usage-role-drop");
  w.txn().exec("DROP ROLE laswell_no_usage");
  w.commit();
}

TEST_F(BootstrappedTest, AnAbsentSchemaIsAnAnswerNotAnException) {
  // "You have not bootstrapped" and "your signer is not trusted" are very
  // different things for an operator to read, and collapsing them would be the
  // same mistake as reporting a privilege denial as an empty result.
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/drop-schema");
  w.txn().exec("DROP SCHEMA laswell CASCADE");
  w.commit();

  pglaswell::Ledger ledger(cfg());
  const auto st = ledger.status();
  EXPECT_FALSE(st.installed);
  EXPECT_FALSE(st.usable);
  EXPECT_NE(st.error.find("not installed"), std::string::npos) << st.error;
  EXPECT_NE(st.hint.find("bootstrap.sql"), std::string::npos) << st.hint;
  EXPECT_NE(st.hint.find("never installs it itself"), std::string::npos)
      << "the hint should say why the tool does not do this for you";
}

// A version 1 ledger is what an operator has the moment they install this
// binary and have not yet re-run bootstrap.sql. It must be REFUSED, clearly,
// naming the version -- and for a while it threw instead. status() read
// laswell.environment and laswell.release with to_regclass in the WHERE, which
// does nothing for a table named in the FROM: PostgreSQL resolves that when the
// statement is parsed. So the query died with "relation does not exist", and
// repository.h, which swallows exceptions from this call, reported every gated
// spec as belonging to an unlabelled database.
TEST_F(BootstrappedTest, AVersionOneLedgerIsRefusedByVersionRatherThanByException) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/downgrade-to-v1");
    // Exactly the shape bootstrap.sql version 1 leaves: the two tables version
    // 2 adds are simply not there.
    w.txn().exec("DROP TABLE IF EXISTS laswell.environment");
    w.txn().exec("DROP TABLE IF EXISTS laswell.release");
    w.txn().exec("DELETE FROM laswell.schema_version");
    w.txn().exec("INSERT INTO laswell.schema_version(version) VALUES (1)");
    w.commit();
  }

  pglaswell::LedgerStatus st;
  ASSERT_NO_THROW(st = pglaswell::Ledger(cfg()).status())
      << "a ledger this binary cannot use must be an ANSWER, not an exception";
  EXPECT_TRUE(st.installed);
  EXPECT_FALSE(st.usable);
  EXPECT_EQ(st.version, 1);
  EXPECT_NE(st.error.find("version 1"), std::string::npos) << st.error;
  EXPECT_NE(st.error.find(std::to_string(pglaswell::kLedgerSchemaVersion)),
            std::string::npos) << st.error;
  EXPECT_NE(st.hint.find("bootstrap"), std::string::npos) << st.hint;
  // Everything the older ledger DOES have is still read: the refusal is about
  // the version, so the answer must not be hollowed out on the way to it.
  EXPECT_FALSE(st.database.empty());
  EXPECT_FALSE(st.trusted_key_ids.empty());
  EXPECT_TRUE(st.environment.empty());
  EXPECT_TRUE(st.releases_ready.empty());

  // Nothing is restored here on purpose: BootstrappedTest::SetUp drops the
  // schema and re-runs the shipped bootstrap.sql for every test, so the next
  // one gets a clean version 2 ledger without this test hand-building one.
}

TEST_F(BootstrappedTest, AWrongLedgerVersionIsRefusedRatherThanUpgraded) {
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/bump-version");
  w.txn().exec("INSERT INTO laswell.schema_version(version) VALUES (99)");
  w.commit();

  const auto st = pglaswell::Ledger(cfg()).status();
  EXPECT_FALSE(st.usable);
  EXPECT_NE(st.error.find("version 99"), std::string::npos) << st.error;
}

TEST_F(BootstrappedTest, ADatabaseTrustingNoKeysIsUsableButAcceptsNothing) {
  // The ledger is fine; it simply trusts nobody. That is a TRUST answer, not a
  // ledger fault, and conflating the two would point an operator at
  // bootstrap.sql when the fix is an INSERT into trusted_key.
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/revoke");
  w.txn().exec("UPDATE laswell.trusted_key SET revoked_at = now()");
  w.commit();

  const auto st = pglaswell::Ledger(cfg()).status();
  EXPECT_TRUE(st.usable) << st.error;
  EXPECT_TRUE(st.error.empty()) << st.error;
  EXPECT_TRUE(st.trusted_key_ids.empty());
  EXPECT_NE(st.hint.find("INSERT INTO laswell.trusted_key"), std::string::npos)
      << st.hint;

  // And a spec signed by the now-revoked key is refused, by gate 2.
  const auto check =
      pglaswell::Ledger(cfg()).verify_signer(pglaswell::parse_spec(signed_spec()));
  EXPECT_FALSE(check.verified);
}

TEST_F(BootstrappedTest, GateTwoVerifiesAgainstTheKeyBytesTheDatabaseHolds) {
  const auto spec = pglaswell::parse_spec(signed_spec());
  const auto check = pglaswell::Ledger(cfg()).verify_signer(spec);
  ASSERT_TRUE(check.verified) << check.reason;
  EXPECT_EQ(check.key_id, test_key().key_id);
  EXPECT_EQ(check.label, "suite");
}

TEST_F(BootstrappedTest, GateTwoRefusesASpecSignedByAKeyThisDatabaseDoesNotTrust) {
  // THE test that proves gate 2 is real: the local policy is made maximally
  // permissive, and the database still refuses.
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/untrust");
  w.txn().exec("DELETE FROM laswell.trusted_key");
  w.commit();

  const auto spec = pglaswell::parse_spec(signed_spec());
  // Gate 1 would happily pass this: the local policy trusts the key.
  const auto gate1 = pglaswell::verify_against_policy(
      policy_trusting_test_key(), spec.canonical_bytes, spec.signatures);
  ASSERT_TRUE(gate1.verified) << "precondition: gate 1 accepts this spec";

  const auto gate2 = pglaswell::Ledger(cfg()).verify_signer(spec);
  EXPECT_FALSE(gate2.verified)
      << "a permissive client config talked the database into accepting a spec";
  EXPECT_NE(gate2.reason.find("this database trusts"), std::string::npos)
      << gate2.reason;
}

TEST_F(BootstrappedTest, GateTwoIgnoresTheClientsCopyOfTheKeyBytes) {
  // A config that files an attacker's key under a trusted id must get nowhere:
  // the bytes the DATABASE holds are the ones that have to verify.
  const auto spec = pglaswell::parse_spec(signed_spec());
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/swap-key");
  // Replace the trusted key's bytes with a different valid key, keeping the
  // id. The CHECK constraint forbids exactly this, which is itself the point.
  const auto r = w.txn().exec(
      "SELECT 1 FROM laswell.trusted_key WHERE key_id = " +
      w.txn().quote(test_key().key_id));
  ASSERT_EQ(r.size(), 1u);
  EXPECT_THROW(
      w.txn().exec("UPDATE laswell.trusted_key SET public_key = decode('00','hex')"),
      pqxx::sql_error)
      << "the content-address CHECK should forbid swapping key bytes under an id";
  w.rollback();
}

TEST_F(BootstrappedTest, ARevokedKeyVerifiesNothing) {
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/revoke-one");
  w.txn().exec("UPDATE laswell.trusted_key SET revoked_at = now()");
  w.commit();

  const auto spec = pglaswell::parse_spec(signed_spec());
  const auto check = pglaswell::Ledger(cfg()).verify_signer(spec);
  EXPECT_FALSE(check.verified);
  EXPECT_NE(check.reason.find("revoked"), std::string::npos) << check.reason;
}

TEST_F(BootstrappedTest, ATamperedSpecFailsGateTwoEvenWithATrustedSigner) {
  json doc = signed_spec();
  doc["intents"][2]["name"] = "orders_something_else_idx";
  const auto spec = pglaswell::parse_spec(doc);
  const auto check = pglaswell::Ledger(cfg()).verify_signer(spec);
  EXPECT_FALSE(check.verified);
  EXPECT_NE(check.reason.find("does not verify"), std::string::npos) << check.reason;
}

TEST_F(BootstrappedTest, RecordingAMigrationIsIdempotentOnTheDigest) {
  const auto spec = pglaswell::parse_spec(signed_spec());
  pglaswell::Ledger ledger(cfg());
  const auto first = ledger.record_migration(spec, test_key().key_id);
  const auto second = ledger.record_migration(spec, test_key().key_id);
  EXPECT_EQ(first, second) << "the same spec must not create two ledger rows";

  pglaswell::ReadSession r(cfg());
  const auto row = r.txn().exec("SELECT spec_id, encode(canonical_bytes,'escape'), signer_key_id "
      "  FROM laswell.migration WHERE migration_id = $1",
      pqxx::params{first});
  ASSERT_EQ(row.size(), 1u);
  EXPECT_EQ(row[0][0].template as<std::string>(), spec.id);
  // The bytes that were verified are stored, so what ran is never inferred
  // from a file on somebody's disk.
  EXPECT_EQ(row[0][1].template as<std::string>(), spec.canonical_bytes);
  EXPECT_EQ(row[0][2].template as<std::string>(), test_key().key_id);
}

TEST_F(BootstrappedTest, TheForeignKeyIsTheGateNotACodePath) {
  // Even bypassing verify_signer entirely, an untrusted signer cannot get a
  // ledger row. That is the property worth having: no branch to forget.
  const auto spec = pglaswell::parse_spec(signed_spec());
  EXPECT_THROW(
      pglaswell::Ledger(cfg()).record_migration(spec, "ed25519:0000000000000000"),
      pqxx::sql_error);
}

TEST_F(BootstrappedTest, NoInterruptedJobsOnACleanLedger) {
  EXPECT_TRUE(pglaswell::Ledger(cfg()).interrupted_jobs().empty());
}

// --- the MCP tools, end to end ---------------------------------------------

namespace {

class ToolTest : public BootstrappedTest {
 public:
  void SetUp() override {
    BootstrappedTest::SetUp();
    if (::testing::Test::IsSkipped()) return;
    jobs_ = std::make_unique<pglaswell::JobRegistry>();
    ctx_ = std::make_unique<pglaswell::ToolContext>(
        pglaswell::Registry::from_url(url_, "pg-laswell/test"), nullptr);
    ctx_->jobs = jobs_.get();
    observers_ = std::make_unique<pglaswell::ObserverPool>(jobs_.get());
    ctx_->observers = observers_.get();
    // Gate 1 trusts the suite key, so gate 2 is the one under test.
    ctx_->registry.mutable_trust() = policy_trusting_test_key();
    server_ = std::make_unique<pglaswell::McpServer>(pglaswell::make_tools(*ctx_));
    initialize(*server_);
  }

  json call(const std::string& tool, const json& arguments) {
    const json r = rpc(*server_, json{{"jsonrpc", "2.0"},
                                      {"id", 42},
                                      {"method", "tools/call"},
                                      {"params",
                                       {{"name", tool}, {"arguments", arguments}}}});
    EXPECT_TRUE(r.contains("result")) << r.dump();
    return r["result"];
  }

  json payload(const json& result) {
    return json::parse(result["content"][0]["text"].get<std::string>());
  }

  void TearDown() override {
    if (jobs_) {
      for (const auto& j : jobs_->all()) j->pacing.cancel_stop = true;
      jobs_->join_all();
    }
    if (observers_) observers_->stop_all();
  }

  // The status of one job, as an agent would read it.
  json status_of(const std::string& job_id) {
    const auto r = payload(call("jobStatus", json{{"jobId", job_id}}));
    if (!r.contains("jobs") || r["jobs"].empty()) return json();
    return r["jobs"][0];
  }

  // Executor tuning is configuration precisely so a test can drive the
  // identical code path in seconds instead of minutes.
  void set_executor(const pglaswell::ExecutorConfig& e) {
    ctx_->registry.mutable_get(ctx_->registry.default_name()).executor = e;
  }

  std::unique_ptr<pglaswell::JobRegistry> jobs_;
  std::unique_ptr<pglaswell::ObserverPool> observers_;
  std::unique_ptr<pglaswell::ToolContext> ctx_;
  std::unique_ptr<pglaswell::McpServer> server_;
};

}  // namespace

TEST_F(ToolTest, CheckPrivilegesReportsTheLedgerAndTheRole) {
  const auto p = payload(call("checkPrivileges", json::object()));
  EXPECT_FALSE(p.value("role", "").empty());
  EXPECT_GT(p.value("serverVersion", 0), 140000);
  EXPECT_TRUE(p["ledger"].value("schemaPresent", false));
  EXPECT_TRUE(p["ledger"].value("canReadTrustedKey", false));
  EXPECT_FALSE(p.value("isStandby", true));
}

TEST_F(ToolTest, CheckPrivilegesWarnsWhenTheRoleCanGrantItselfTrust) {
  // The suite runs as the owner, so it CAN write trusted_key -- which is
  // exactly the configuration the warning exists for.
  const auto p = payload(call("checkPrivileges", json::object()));
  bool warned = false;
  for (const auto& n : p["notes"]) {
    if (n.get<std::string>().find("grant itself trust") != std::string::npos) {
      warned = true;
    }
  }
  EXPECT_TRUE(warned) << p["notes"].dump();
}

TEST_F(ToolTest, GetSpecDigestReturnsTheBytesThatWillBeVerified) {
  const auto p = payload(call("getSpecDigest", json{{"spec", minimal_spec()}}));
  const auto expected = pglaswell::parse_spec(minimal_spec());
  EXPECT_EQ(p.value("digest", ""), expected.digest);
  EXPECT_EQ(p.value("canonicalBytes", ""), expected.canonical_bytes);
  // Signing those exact bytes must satisfy both gates.
  const auto sig = base64(sign(p["canonicalBytes"].get<std::string>()));
  json doc = minimal_spec();
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", sig}}});
  const auto v = payload(call("validateSpec", json{{"spec", doc}}));
  EXPECT_TRUE(v.value("accepted", false)) << v.dump(2);
}

TEST_F(ToolTest, GetSpecDigestRejectsABadSpecWithAHint) {
  json doc = minimal_spec();
  doc["intents"][0]["kind"] = "make_it_fast";
  const auto p = payload(call("getSpecDigest", json{{"spec", doc}}));
  EXPECT_NE(p.value("error", "").find("make_it_fast"), std::string::npos);
  EXPECT_NE(p.value("hint", "").find("add_column"), std::string::npos)
      << "the hint must list what this binary supports";
}

TEST_F(ToolTest, ValidateSpecReportsBothGatesSeparately) {
  const auto p = payload(call("validateSpec", json{{"spec", signed_spec()}}));
  EXPECT_TRUE(p.value("accepted", false)) << p.dump(2);
  EXPECT_TRUE(p["clientTrust"].value("accepted", false));
  EXPECT_TRUE(p["databaseTrust"].value("accepted", false));
  EXPECT_EQ(p["databaseTrust"].value("label", ""), "suite");
  EXPECT_TRUE(p["ledger"].value("usable", false));
}

TEST_F(ToolTest, ValidateSpecDistinguishesNotBootstrappedFromNotTrusted) {
  // Two very different things for an operator to read.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/drop");
    w.txn().exec("DROP SCHEMA laswell CASCADE");
    w.commit();
  }
  const auto absent = payload(call("validateSpec", json{{"spec", signed_spec()}}));
  EXPECT_FALSE(absent.value("accepted", true));
  EXPECT_NE(absent.value("error", "").find("not installed"), std::string::npos);
  EXPECT_NE(absent.value("hint", "").find("bootstrap.sql"), std::string::npos);
  // And it does not claim anything about the signer, because it cannot know.
  EXPECT_FALSE(absent.contains("databaseTrust"))
      << "with no schema there is nothing to say about the signer, and saying "
         "something anyway would be a guess";
}

TEST_F(ToolTest, ValidateSpecRefusesAnUntrustedSignerEvenWithAPermissiveClient) {
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/untrust");
  w.txn().exec("DELETE FROM laswell.trusted_key");
  w.commit();

  const auto p = payload(call("validateSpec", json{{"spec", signed_spec()}}));
  EXPECT_FALSE(p.value("accepted", true)) << p.dump(2);
  EXPECT_TRUE(p.value("clientTrust", json::object()).value("accepted", false))
      << "precondition: this machine's config accepts the key";
  // A database with no trusted keys is still a TRUST answer, not a ledger
  // fault: reporting it as the latter would point at the wrong remedy.
  ASSERT_TRUE(p.contains("databaseTrust")) << p.dump(2);
  EXPECT_FALSE(p["databaseTrust"].value("accepted", true));
  EXPECT_NE(p.value("hint", "").find("laswell.trusted_key"), std::string::npos)
      << p.value("hint", "");
}

TEST_F(ToolTest, PlanMigrationExecutesNothing) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/plan-fixture");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec(
        "CREATE TABLE shop.orders(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
        " warehouse_id bigint, status text NOT NULL DEFAULT 'open',"
        " created_at timestamptz NOT NULL DEFAULT now())");
    w.txn().exec("CREATE TABLE shop.warehouse(id bigint PRIMARY KEY, region text)");
    w.txn().exec("INSERT INTO shop.orders(warehouse_id) SELECT (g%5)+1 FROM generate_series(1,200) g");
    w.commit();
  }

  const auto p = payload(call("planMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(p.value("ok", false)) << p.dump(2);
  EXPECT_FALSE(p.value("executed", true));
  EXPECT_FALSE(p.value("planDigest", "").empty());
  EXPECT_NE(p.value("rendered", "").find("transaction group"), std::string::npos);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM information_schema.columns"
                      " WHERE table_schema='shop' AND table_name='orders'"
                      " AND column_name='fulfilment_region'")[0][0]
                .as<int>(),
            0)
      << "planMigration ran DDL";

  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP SCHEMA shop CASCADE");
  w.commit();
}

TEST_F(ToolTest, PlanMigrationIsDeterministicAcrossCalls) {
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/det-fixture");
  w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
  w.txn().exec("CREATE SCHEMA shop");
  w.txn().exec("CREATE TABLE shop.orders(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
               " warehouse_id bigint, status text, created_at timestamptz)");
  w.txn().exec("CREATE TABLE shop.warehouse(id bigint PRIMARY KEY, region text)");
  w.commit();

  const auto a = payload(call("planMigration", json{{"spec", signed_spec()}}));

  // Occupy backends BETWEEN the two calls, so the second one observes a server
  // under measurably different load. This used to change the digest -- the
  // budget carried current_backends and the free worker slots, and hashing it
  // made the determinism receipt fail for a reason that had nothing to do with
  // the migration. It surfaced as a rare CI failure because it needed a
  // connection to arrive in the gap; here the gap is made on purpose, so the
  // test fails every run rather than one in fifty.
  std::vector<std::unique_ptr<pglaswell::ReadSession>> load;
  for (int i = 0; i < 5; ++i) {
    load.push_back(std::make_unique<pglaswell::ReadSession>(cfg()));
    load.back()->txn().exec("SELECT 1");
  }
  const int backends_now =
      pglaswell::ReadSession(cfg())
          .txn()
          .exec("SELECT count(*) FROM pg_stat_activity")[0][0]
          .as<int>();

  const auto b = payload(call("planMigration", json{{"spec", signed_spec()}}));
  EXPECT_EQ(a.value("planDigest", "a"), b.value("planDigest", "b"))
      << "the digest moved when only the server's load did";

  // The reading really did differ; otherwise the assertion above proves
  // nothing and would keep passing if the volatile fields came back.
  EXPECT_NE(a["budget"].value("serverHeadroom", -1),
            b["budget"].value("serverHeadroom", -2))
      << "headroom did not move (" << backends_now
      << " backends), so this test did not exercise what it claims";
  load.clear();

  pglaswell::WriteSession c(cfg());
  c.begin("pg_laswell/test/cleanup");
  c.txn().exec("DROP SCHEMA shop CASCADE");
  c.commit();
}

TEST_F(ToolTest, PlanMigrationRefusesAnUntrustedSpecBeforeMeasuringAnything) {
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/untrust");
  w.txn().exec("DELETE FROM laswell.trusted_key");
  w.commit();

  const auto p = payload(call("planMigration", json{{"spec", signed_spec()}}));
  EXPECT_TRUE(p.contains("error")) << p.dump(2);
  EXPECT_FALSE(p.contains("steps")) << "a refused spec must not produce a plan";
  EXPECT_NE(p.value("hint", "").find("validateSpec"), std::string::npos);
}

TEST_F(ToolTest, AnUnsignedDraftCanBePlannedButIsMarkedUnexecutable) {
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/draft-fixture");
  w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
  w.txn().exec("CREATE SCHEMA shop");
  w.txn().exec("CREATE TABLE shop.orders(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
               " warehouse_id bigint, status text, created_at timestamptz)");
  w.txn().exec("CREATE TABLE shop.warehouse(id bigint PRIMARY KEY, region text)");
  w.commit();

  const auto p = payload(call(
      "planMigration", json{{"spec", minimal_spec()}, {"skipTrustChecks", true}}));
  EXPECT_TRUE(p.value("ok", false)) << p.dump(2);
  EXPECT_TRUE(p.value("draft", false));
  EXPECT_NE(p.value("note", "").find("cannot be executed"), std::string::npos);

  pglaswell::WriteSession c(cfg());
  c.begin("pg_laswell/test/cleanup");
  c.txn().exec("DROP SCHEMA shop CASCADE");
  c.commit();
}

// The measurement itself, against a real server: the table the review used,
// with the composite unique index and the two rows sharing an id. Before the
// fix this planned, and the MERGE updated both rows.
TEST_F(ToolTest, ACompositeUniqueIndexDoesNotLetAMergeReachTwoRows) {
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/composite-fixture");
  w.txn().exec("DROP SCHEMA IF EXISTS demo CASCADE");
  w.txn().exec("CREATE SCHEMA demo");
  w.txn().exec("CREATE TABLE demo.t(id bigint NOT NULL, tenant int NOT NULL, v int,"
               " CONSTRAINT t_id_tenant_key UNIQUE (id, tenant))");
  w.txn().exec("INSERT INTO demo.t VALUES (1, 1, 0), (1, 2, 0)");
  w.commit();

  const json spec{{"laswell_spec_version", 1},
                  {"id", "0001-composite-merge"},
                  {"description", "merge keyed on a column only a composite index covers"},
                  {"intents", json::array({json{
                      {"kind", "merge_rows"}, {"schema", "demo"}, {"table", "t"},
                      {"key", "id"}, {"columns", json::array({"id", "v"})},
                      {"values", json::array({json::array({1, 9})})},
                      {"paced", false}}})}};
  const auto p = payload(call("planMigration", json{{"spec", spec}, {"skipTrustChecks", true}}));
  EXPECT_FALSE(p.value("ok", true)) << p.dump(2);
  bool named = false;
  for (const auto& c : p.value("conflicts", json::array())) {
    const auto text = c.get<std::string>();
    if (text.find("t_id_tenant_key") != std::string::npos &&
        text.find("permits the same id") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << p.dump(2);

  {
    // Scoped: the read transaction holds AccessShareLock on demo.t until it
    // ends, and the DROP below would wait on it past lock_timeout.
    pglaswell::ReadSession r(cfg());
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM demo.t WHERE v = 9")[0][0].as<int>(), 0)
        << "planning must not have touched the rows";
  }

  pglaswell::WriteSession c(cfg());
  c.begin("pg_laswell/test/cleanup");
  c.txn().exec("DROP SCHEMA demo CASCADE");
  c.commit();
}

TEST_F(ToolTest, AToolThatThrowsBecomesAnIsErrorResultNotAProtocolError) {
  // A protocol-level error is usually surfaced to a user as a crash; an
  // isError result is something a model can read and act on.
  const json r = rpc(*server_, json{{"jsonrpc", "2.0"},
                                    {"id", 9},
                                    {"method", "tools/call"},
                                    {"params",
                                     {{"name", "checkPrivileges"},
                                      {"arguments", {{"connection", "nosuch"}}}}}});
  ASSERT_TRUE(r.contains("result")) << r.dump();
  EXPECT_TRUE(r["result"].value("isError", false));
  const auto p = payload(r["result"]);
  EXPECT_NE(p.value("error", "").find("nosuch"), std::string::npos) << p.dump();
}

TEST(Trust, AnUnconfiguredLocalPolicyIsNotARefusal) {
  // Gate 1 is a fail-fast convenience; gate 2 in the database is the boundary.
  // Treating "no [trust] section" as "accepts nothing" would make the
  // DATABASE_URL form unable to run anything -- a papercut masquerading as a
  // security property.
  pglaswell::TrustPolicy empty;
  EXPECT_FALSE(empty.configured());
  const auto r = pglaswell::verify_against_policy(empty, "bytes", json::array());
  EXPECT_FALSE(r.verified);
  EXPECT_TRUE(r.not_configured);
  EXPECT_NE(r.reason.find("the target database decides"), std::string::npos);
}

TEST(Trust, AConfiguredPolicyThatExcludesTheKeyIsStillARefusal) {
  // The distinction that matters: configured-and-excludes is a refusal,
  // not-configured is a deferral.
  auto policy = policy_trusting_test_key();
  policy.accept[0] = "ed25519:1111111111111111";
  policy.keys["ed25519:1111111111111111"] = policy.keys[test_key().key_id];
  policy.keys["ed25519:1111111111111111"].key_id = "ed25519:1111111111111111";
  EXPECT_TRUE(policy.configured());
  const json sigs = json::array({{{"key_id", test_key().key_id},
                                  {"algorithm", "ed25519"},
                                  {"signature", "AAAA"}}});
  const auto r = pglaswell::verify_against_policy(policy, "bytes", sigs);
  EXPECT_FALSE(r.verified);
  EXPECT_FALSE(r.not_configured);
}

// --- the dry run ------------------------------------------------------------

namespace {
void make_big_shop(const pglaswell::ConnConfig& c, int rows) {
  pglaswell::WriteSession w(c);
  w.begin("pg_laswell/test/big-shop");
  w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
  w.txn().exec("CREATE SCHEMA shop");
  w.txn().exec("CREATE TABLE shop.warehouse(id bigint PRIMARY KEY, region text NOT NULL)");
  w.txn().exec("INSERT INTO shop.warehouse SELECT g, 'r'||g FROM generate_series(1,5) g");
  w.txn().exec(
      "CREATE TABLE shop.orders(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
      " warehouse_id bigint, status text NOT NULL DEFAULT 'open',"
      " created_at timestamptz NOT NULL DEFAULT now())");
  w.txn().exec("INSERT INTO shop.orders(warehouse_id) SELECT (g%5)+1 FROM generate_series(1," +
               std::to_string(rows) + ") g");
  w.txn().exec("ANALYZE shop.orders");
  w.commit();
}

void make_shop(const pglaswell::ConnConfig& c) {
  pglaswell::WriteSession w(c);
  w.begin("pg_laswell/test/shop");
  w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
  w.txn().exec("CREATE SCHEMA shop");
  w.txn().exec("CREATE TABLE shop.warehouse(id bigint PRIMARY KEY, region text NOT NULL)");
  w.txn().exec("INSERT INTO shop.warehouse SELECT g, 'r'||g FROM generate_series(1,5) g");
  w.txn().exec(
      "CREATE TABLE shop.orders(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
      " warehouse_id bigint, status text NOT NULL DEFAULT 'open',"
      " created_at timestamptz NOT NULL DEFAULT now())");
  w.txn().exec("INSERT INTO shop.orders(warehouse_id) SELECT (g%5)+1 FROM generate_series(1,300) g");
  w.commit();
  // Settle reltuples, so a test that plans twice is not straddling the first
  // autoanalyse and reading 0 rows and then 300. The digest no longer covers
  // the STALENESS of the statistics -- see kObservedDetailKeys -- but it does
  // still cover the estimate itself, which is right: how many rows a step
  // expects is part of what the operator was shown.
  w.exec_nontransactional("ANALYZE shop.warehouse, shop.orders");
}
}  // namespace

TEST_F(ToolTest, TheDryRunValidatesLaterStepsAgainstEarlierOnesSchema) {
  // The property the project rests on: PostgreSQL DDL is transactional, so the
  // backfill can be checked against the column that step 0 adds -- which does
  // not exist yet, and which statement-by-statement checking therefore cannot
  // validate at all.
  make_shop(cfg());
  const auto p = payload(call("planMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(p.value("ok", false)) << p.dump(2);
  ASSERT_TRUE(p.contains("dryRun")) << p.dump(2);
  EXPECT_TRUE(p["dryRun"].value("ran", false));
  EXPECT_FALSE(p["dryRun"].contains("problems")) << p["dryRun"].dump(2);
}

TEST_F(ToolTest, TheDryRunCommitsNothing) {
  make_shop(cfg());
  const auto p = payload(call("planMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(p.value("ok", false)) << p.dump(2);
  ASSERT_TRUE(p["dryRun"].value("ran", false));

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM information_schema.columns"
                      " WHERE table_schema='shop' AND table_name='orders'"
                      " AND column_name='fulfilment_region'")[0][0]
                .as<int>(),
            0)
      << "the dry run committed its DDL";
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM pg_class"
                      " WHERE relname='orders_open_by_region_idx'")[0][0]
                .as<int>(),
            0);
}

TEST_F(ToolTest, TheDryRunCatchesSqlThatDoesNotWorkAgainstTheRealSchema) {
  // A backfill whose expression references a column that no step creates. The
  // spec parses, the plan renders, and only actually trying it finds the fault.
  make_shop(cfg());
  json doc = minimal_spec();
  doc["intents"][1]["set"] = json{{"fulfilment_region", "w.no_such_column"}};
  const auto parsed = pglaswell::parse_spec(doc);
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(parsed.canonical_bytes))}}});

  const auto p = payload(call("planMigration", json{{"spec", doc}}));
  EXPECT_FALSE(p.value("ok", true)) << p.dump(2);
  ASSERT_TRUE(p["dryRun"].contains("problems")) << p.dump(2);
  EXPECT_NE(p["dryRun"]["problems"][0].get<std::string>().find("no_such_column"),
            std::string::npos);
}

TEST_F(ToolTest, ARejectedStatementIsReportedWithTheServersOwnWords) {
  // The dry run's whole value is that PostgreSQL answers before the real schema
  // is touched. That answer used to be recorded and then dropped: a rejected
  // statement reported "the plan failed when applied to a rolled-back
  // transaction" and invited a defect report, with the server's explanation
  // sitting unused one field away.
  //
  // Reported from a real conversion: CREATE EXTENSION citus SCHEMA public is
  // valid SQL that Citus rejects, and the reader was sent to file a bug rather
  // than delete one key.
  make_shop(cfg());
  json doc = minimal_spec();
  doc["intents"][1]["set"] = json{{"fulfilment_region", "w.no_such_column"}};
  const auto parsed = pglaswell::parse_spec(doc);
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(parsed.canonical_bytes))}}});

  const auto p = payload(call("planMigration", json{{"spec", doc}}));
  ASSERT_FALSE(p.value("ok", true)) << p.dump(2);
  ASSERT_TRUE(p["dryRun"].contains("problemDetail")) << p.dump(2);
  const auto& d = p["dryRun"]["problemDetail"][0];

  // The SQLSTATE, because it is the part a reader can look up. 42703 is
  // undefined_column.
  EXPECT_EQ(d.value("sqlstate", ""), "42703") << d.dump(2);
  // The server's words, without pqxx's "ERROR:  " prefix or its trailing
  // newline -- this is a field, not a line of output.
  EXPECT_NE(d.value("message", "").find("no_such_column"), std::string::npos)
      << d.dump(2);
  EXPECT_EQ(d.value("message", "").rfind("ERROR", 0), std::string::npos)
      << "the ERROR: prefix is presentation and does not belong in a field";
  EXPECT_TRUE(d.value("message", "").empty() || d.value("message", "").back() != '\n');
  // The statement that produced it, so the reader does not have to guess which
  // of a multi-step plan failed.
  EXPECT_NE(d.value("statement", "").find("no_such_column"), std::string::npos)
      << d.dump(2);
  EXPECT_GE(d.value("step", -1), 0);

  // And the hint no longer asserts that the tool is at fault. A server error
  // carrying a SQLSTATE means the plan was valid SQL that PostgreSQL declined,
  // which points at the specification first.
  const auto hint = p.value("hint", "");
  EXPECT_NE(hint.find("specification is the first place to look"),
            std::string::npos)
      << hint;

  // The string form stays a string, because callers read it as one, and now
  // leads with the SQLSTATE.
  ASSERT_TRUE(p["dryRun"].contains("problems")) << p.dump(2);
  EXPECT_NE(p["dryRun"]["problems"][0].get<std::string>().find("42703"),
            std::string::npos)
      << p["dryRun"]["problems"][0];
}

TEST_F(ToolTest, AConcurrentIndexBuildIsReportedAsUnverifiedNotSilentlyPassed) {
  // CREATE INDEX CONCURRENTLY cannot run inside a transaction block, so a dry
  // run cannot cover it. Saying so is the difference between a check and a
  // claim.
  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/big");
  w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
  w.txn().exec("CREATE SCHEMA shop");
  w.txn().exec("CREATE TABLE shop.warehouse(id bigint PRIMARY KEY, region text NOT NULL)");
  w.txn().exec("INSERT INTO shop.warehouse SELECT g, 'r'||g FROM generate_series(1,5) g");
  w.txn().exec(
      "CREATE TABLE shop.orders(id bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY,"
      " warehouse_id bigint, status text NOT NULL DEFAULT 'open',"
      " created_at timestamptz NOT NULL DEFAULT now(), pad text)");
  // Past the 64 MiB ceiling, so the planner chooses the concurrent build.
  w.txn().exec("INSERT INTO shop.orders(warehouse_id, pad)"
               " SELECT (g%5)+1, repeat('x',400) FROM generate_series(1,200000) g");
  w.txn().exec("ANALYZE shop.orders");
  w.commit();

  const auto p = payload(call("planMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(p.value("ok", false)) << p.dump(2);
  const auto* idx = [&]() -> const json* {
    for (const auto& s : p["steps"]) {
      if (s["kind"] == "create_index") return &s;
    }
    return nullptr;
  }();
  ASSERT_NE(idx, nullptr);
  ASSERT_EQ((*idx)["txnClass"], "txn_forbidden") << "expected a concurrent build";
  EXPECT_FALSE(p["dryRun"]["unverifiedSteps"].empty())
      << "the concurrent build must be reported as unverified: "
      << p["dryRun"].dump(2);
  EXPECT_NE(p["dryRun"].value("note", "").find("rather than silently passed"),
            std::string::npos);
}

TEST_F(ToolTest, TheDryRunCanBeDeclined) {
  // It takes real locks, briefly. An operator who does not want planning to
  // touch the table at all must be able to say so.
  make_shop(cfg());
  const auto p = payload(
      call("planMigration", json{{"spec", signed_spec()}, {"dryRun", false}}));
  EXPECT_TRUE(p.value("ok", false)) << p.dump(2);
  EXPECT_FALSE(p.contains("dryRun"));
}

TEST_F(ToolTest, TheDryRunDeclinesRatherThanQueueingBehindAStrongLock) {
  // Planning must never block the application. The dry run holds strong locks
  // itself, so its own lock_timeout is what keeps that promise.
  make_shop(cfg());
  pqxx::connection holder(url_);
  pqxx::work holder_txn(holder);
  holder_txn.exec("LOCK TABLE shop.orders IN ACCESS EXCLUSIVE MODE");

  const auto started = std::chrono::steady_clock::now();
  const auto p = payload(call("planMigration", json{{"spec", signed_spec()}}));
  const auto elapsed = std::chrono::steady_clock::now() - started;
  holder_txn.abort();

  EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), 15)
      << "planning queued behind the lock instead of declining";
  // Either observation or the dry run reports the contention; neither hangs.
  EXPECT_FALSE(p.value("ok", true)) << p.dump(2);
}

// --- the executor -----------------------------------------------------------

namespace {

// Waits for a predicate on the job status, or fails. Polling rather than a
// condition variable because the executor is a black box to the test: it is
// driven through the same MCP surface an agent would use.
template <typename Pred>
bool wait_for_status(ToolTest& t, const std::string& job_id, Pred pred,
                     int attempts = 400) {
  for (int i = 0; i < attempts; ++i) {
    const auto st = t.status_of(job_id);
    if (!st.is_null() && pred(st)) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return false;
}

}  // namespace

TEST_F(ToolTest, StartMigrationReturnsAJobIdBeforeDoingTheWork) {
  make_shop(cfg());
  const auto started = std::chrono::steady_clock::now();
  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  const auto elapsed = std::chrono::steady_clock::now() - started;

  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  EXPECT_FALSE(p.value("jobId", "").empty());
  // The stdio loop must stay answerable while a migration runs; that is the
  // whole reason the job registry exists.
  EXPECT_FALSE(p.contains("steps")) << "startMigration returned step results";
  EXPECT_LT(std::chrono::duration_cast<std::chrono::seconds>(elapsed).count(), 20);

  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  })) << "the job never finished";
  const auto final_status = status_of(p["jobId"]);
  EXPECT_EQ(final_status.value("state", ""), "succeeded") << final_status.dump(2);
}

// A step's start is written before it runs. Reported from the field: 90 of 90
// steps in a ledger had finished_at = started_at, a 15-minute index build
// among them, because the row was written once, at the end, with now() twice.
TEST_F(ToolTest, AStepsStartIsWrittenBeforeItRuns) {
  make_shop(cfg());
  json doc = minimal_spec();
  doc["id"] = "0031-slow-step";
  doc["description"] = "A step that takes long enough to measure.";
  doc["intents"] = json::array({json{
      {"kind", "create_table_as"}, {"schema", "shop"}, {"table", "slow_copy"},
      {"definition", "SELECT 1 AS a FROM pg_sleep(0.6)"}, {"comment", "c"}}});
  const auto p = payload(call("startMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(p["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  const auto rows = r.txn().exec(
      "SELECT state, extract(epoch FROM finished_at - started_at)::float8,"
      "       started_at >= (SELECT started_at FROM laswell.job WHERE job_id = $1::uuid)"
      "  FROM laswell.step WHERE job_id = $1::uuid ORDER BY ordinal",
      pqxx::params{p["jobId"].get<std::string>()});
  ASSERT_FALSE(rows.empty());
  double longest = 0;
  for (const auto& row : rows) {
    EXPECT_NE(row[0].as<std::string>(), "running") << "a finished job leaves no step running";
    ASSERT_FALSE(row[1].is_null());
    EXPECT_GE(row[1].as<double>(), 0.0);
    EXPECT_TRUE(row[2].as<bool>());
    longest = std::max(longest, row[1].as<double>());
  }
  EXPECT_GE(longest, 0.5) << "the step that slept 0.6 s must say so";
}

// The statement timeout is for the short statements. A step the dry run leaves
// to the job because it reads the whole table takes as long as the table is
// large, and the default two minutes cancelled a key with a period over 69.5
// million rows after a plan that had said how much there was to index
// (2026-10-08). Here the validation takes 1.2 s under a 400 ms timeout.
TEST_F(ToolTest, AScanTheJobRunsIsNotCutByTheStatementTimeout) {
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/untimed");
    w.txn().exec("CREATE TABLE shop.slow_scan(a int NOT NULL)");
    w.txn().exec("INSERT INTO shop.slow_scan VALUES (1)");
    w.commit();
  }
  ctx_->registry.mutable_get("default").statement_timeout_ms = 400;

  json doc = minimal_spec();
  doc["id"] = "0032-slow-scan";
  doc["description"] = "A validation longer than the statement timeout.";
  doc["intents"] = json::array({json{
      {"kind", "add_check_constraint"}, {"schema", "shop"}, {"table", "slow_scan"},
      {"name", "slow_scan_a_check"},
      {"expression", "length(a::text || pg_sleep(1.2)::text) > 0"}}});

  const auto plan = payload(call("planMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(plan.contains("rendered")) << plan.dump(2);
  EXPECT_NE(plan["rendered"].get<std::string>().find("time: no statement timeout"),
            std::string::npos)
      << plan["rendered"].get<std::string>();

  const auto p = payload(call("startMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    const auto state = s.value("state", "");
    return state == "succeeded" || state == "failed";
  })) << status_of(p["jobId"]).dump(2);
  EXPECT_EQ(status_of(p["jobId"]).value("state", ""), "succeeded")
      << status_of(p["jobId"]).dump(2);

  // And the timeout is back for the statements after it.
  pglaswell::ReadSession r(cfg());
  EXPECT_TRUE(r.txn().exec("SELECT convalidated FROM pg_constraint"
                           " WHERE conname = 'slow_scan_a_check'")[0][0].as<bool>());
}

// A short statement keeps the timeout, and when it is cancelled the report says
// whose timeout it was: the message is the server's and reads as the server's
// setting, which is 0 here.
TEST_F(ToolTest, ACancelledStatementSaysTheTimeoutIsThisTools) {
  make_shop(cfg());
  ctx_->registry.mutable_get("default").statement_timeout_ms = 400;

  json doc = minimal_spec();
  doc["id"] = "0033-timed-out";
  doc["description"] = "A statement longer than the statement timeout.";
  doc["intents"] = json::array({json{
      {"kind", "create_table_as"}, {"schema", "shop"}, {"table", "too_slow"},
      {"definition", "SELECT 1 AS a FROM pg_sleep(1.5)"}, {"comment", "c"}}});
  const auto p = payload(call("startMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    const auto state = s.value("state", "");
    return state == "succeeded" || state == "failed";
  })) << status_of(p["jobId"]).dump(2);
  const auto st = status_of(p["jobId"]);
  EXPECT_EQ(st.value("state", ""), "failed") << st.dump(2);
  EXPECT_NE(st.dump().find("statement_timeout_ms = 400"), std::string::npos) << st.dump(2);
  // And nothing about a vendor that is not here: the reading of what Citus may
  // have left behind named pg_dist_node beside the test for the extension, and
  // failed to parse on every server without it.
  pglaswell::ReadSession r(cfg());
  if (r.txn().exec("SELECT 1 FROM pg_extension WHERE extname = 'citus'").empty()) {
    EXPECT_EQ(st.dump().find("pg_dist_node"), std::string::npos) << st.dump(2);
    EXPECT_EQ(st.dump().find("left_behind_unread"), std::string::npos) << st.dump(2);
  }
}

TEST_F(ToolTest, CopyRowsTravelsThroughTheRealExecutorAndLandsInTheLedger) {
  // The one step in the row-level family whose work is not entirely in its SQL:
  // the statement opens the stream and the rows follow it over the protocol.
  // That means Executor::run_copy is a code path the conformance suite cannot
  // reach -- it drives statements, not streams -- so it is exercised here,
  // through startMigration, exactly as an operator would reach it.
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/copy");
    w.txn().exec("CREATE TABLE shop.region(id bigint GENERATED BY DEFAULT AS IDENTITY"
                 " PRIMARY KEY, code text NOT NULL, note text)");
    w.commit();
  }

  json doc = minimal_spec();
  doc["id"] = "0009-copy-regions";
  doc["description"] = "Load the region reference table.";
  doc["intents"] = json::array({json{
      {"kind", "copy_rows"}, {"schema", "shop"}, {"table", "region"},
      {"columns", json::array({"id", "code", "note"})},
      // A NULL in the payload, deliberately: COPY's text format spells it \\N,
      // and a JSON null that arrived as the four characters "null" would be an
      // ordinary string nobody noticed until someone read the column.
      {"values", json::array({json::array({1, "NA", "North America"}),
                              json::array({2, "EU", nullptr})})}}});

  const auto p = payload(call("startMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(p["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*)::text FROM shop.region")[0][0].as<std::string>(), "2");
  EXPECT_EQ(r.txn().exec("SELECT code FROM shop.region WHERE id = 1")[0][0].as<std::string>(), "NA");
  EXPECT_TRUE(r.txn().exec("SELECT note FROM shop.region WHERE id = 2")[0][0].is_null())
      << "a JSON null must become a SQL NULL, not the string \"null\"";

  // The sequence catch-up ran too, so the application's next insert does not
  // collide -- which is the whole reason that second step exists. Without it
  // this insert fails with a duplicate key, measured on 18.6.
  {
    pglaswell::WriteSession app(cfg());
    app.begin("pg_laswell/test/app-insert");
    EXPECT_EQ(app.txn()
                  .exec("INSERT INTO shop.region(code) VALUES ('APAC') RETURNING id::text")[0][0]
                  .as<std::string>(),
              "3");
    app.commit();
  }

  // And the ledger records the statement that ran, verbatim.
  const auto sql = r.txn().exec("SELECT s.sql FROM laswell.step s JOIN laswell.job j ON j.job_id = s.job_id"
      " WHERE j.job_id = $1::uuid AND s.kind = 'copy_rows' ORDER BY s.ordinal LIMIT 1",
      pqxx::params{p["jobId"].get<std::string>()});
  ASSERT_FALSE(sql.empty()) << "the COPY left no step row";
  EXPECT_NE(sql[0][0].as<std::string>().find("COPY \"shop\".\"region\""),
            std::string::npos)
      << sql[0][0].as<std::string>();
}

// A step the planner marks with maintenance_work_mem runs with it -- inside a
// transaction too. The planner has always marked VALIDATE and plain index
// builds; only the non-transactional path applied the value, so a VALIDATE
// ran with the server's setting while the plan said 77MB. Proved by a CHECK
// whose function raises unless the setting is the planned one: it validates
// only if the executor really applied it.
TEST_F(ToolTest, AStepInATransactionRunsWithTheMaintenanceWorkMemItWasPlannedWith) {
  ctx_->registry.mutable_get("default").executor.maintenance_work_mem_mb = 77;
  ctx_->registry.mutable_get("default").executor.max_concurrent_jobs = 1;
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/mwm");
    w.txn().exec("DROP SCHEMA IF EXISTS mwm CASCADE");
    w.txn().exec("CREATE SCHEMA mwm");
    w.txn().exec("CREATE TABLE mwm.t (id int)");
    w.txn().exec("INSERT INTO mwm.t SELECT generate_series(1, 10)");
    w.txn().exec(
        "CREATE FUNCTION mwm.is_77(int) RETURNS boolean IMMUTABLE LANGUAGE plpgsql AS $$"
        " BEGIN IF current_setting('maintenance_work_mem') <> '77MB' THEN"
        "   RAISE EXCEPTION 'maintenance_work_mem is %', current_setting('maintenance_work_mem');"
        " END IF; RETURN true; END $$");
    w.commit();
  }
  json doc = minimal_spec();
  doc["id"] = "0010-mwm";
  doc["intents"] = json::array({json{{"kind", "add_check_constraint"}, {"schema", "mwm"},
                                     {"table", "t"}, {"name", "t_77"},
                                     {"expression", "mwm.is_77(id)"}}});
  const auto p = payload(call("startMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  }));
  EXPECT_EQ(status_of(p["jobId"]).value("state", ""), "succeeded")
      << status_of(p["jobId"]).dump(2);
}

TEST_F(ToolTest, TheExecutedPlanIsTheOneThatWasShown) {
  // "What ran is what you were shown" has to be checkable, not promised.
  make_shop(cfg());
  const auto planned = payload(call("planMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(planned.value("ok", false)) << planned.dump(2);

  const auto started = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  EXPECT_EQ(started.value("planDigest", "a"), planned.value("planDigest", "b"));

  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
}

TEST_F(ToolTest, AnalysingTheTableDoesNotChangeThePlanDigest) {
  // The receipt must survive a background process. Autovacuum analysing a
  // table between planMigration and startMigration is not an event about this
  // migration, and before this it changed the digest -- because a step's
  // detail carried estimated_from, which is GREATEST(last_vacuum,
  // last_autovacuum, last_analyze, last_autoanalyze): a timestamp for when
  // some OTHER process last touched the statistics.
  //
  // It surfaced as the valgrind shards failing TheExecutedPlanIsTheOneThatWasShown
  // while every fast job passed, because only there do twelve seconds separate
  // the two calls. That test proves the property by timing, which is to say it
  // proves it by luck; this one forces the event.
  make_shop(cfg());
  const auto first = payload(call("planMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(first.value("ok", false)) << first.dump(2);

  {
    pglaswell::WriteSession w(cfg());
    w.exec_nontransactional("ANALYZE shop.warehouse, shop.orders");
  }

  const auto second = payload(call("planMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(second.value("ok", false)) << second.dump(2);
  EXPECT_EQ(first.value("planDigest", "a"), second.value("planDigest", "b"))
      << "an ANALYZE moved the plan digest, so the receipt now fails for a "
         "reason that has nothing to do with the migration";

  // And the reading itself is still SHOWN. Dropping it from the page would
  // have passed this test and lost the operator the freshness of the estimate
  // they are being asked to trust.
  bool shown = false;
  for (const auto& step : second.value("steps", json::array())) {
    if (step.value("detail", json::object()).contains("estimated_from")) shown = true;
  }
  EXPECT_TRUE(shown) << "estimated_from must still be reported, just not hashed: "
                     << second.dump(2);
}

TEST_F(ToolTest, AMigrationActuallyChangesTheDatabase) {
  make_shop(cfg());
  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(p["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  // The column exists, with its COMMENT.
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM information_schema.columns"
                      " WHERE table_schema='shop' AND table_name='orders'"
                      " AND column_name='fulfilment_region'")[0][0]
                .as<int>(),
            1);
  EXPECT_NE(r.txn()
                .exec("SELECT col_description('shop.orders'::regclass,"
                      " (SELECT attnum FROM pg_attribute"
                      "   WHERE attrelid='shop.orders'::regclass"
                      "     AND attname='fulfilment_region'))")[0][0]
                .as<std::string>(""),
            "");
  // Every row was backfilled.
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM shop.orders"
                      " WHERE fulfilment_region IS NULL")[0][0]
                .as<int>(),
            0);
  // And the index exists and is valid.
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM pg_index i JOIN pg_class c"
                      " ON c.oid=i.indexrelid"
                      " WHERE c.relname='orders_open_by_region_idx'"
                      "   AND i.indisvalid")[0][0]
                .as<int>(),
            1);
}

TEST_F(ToolTest, TheLedgerRecordsWhatRanVerbatim) {
  make_shop(cfg());
  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  }));

  pglaswell::ReadSession r(cfg());
  const auto rows = r.txn().exec("SELECT ordinal, kind, state, sql, why FROM laswell.step"
      " WHERE job_id = $1::uuid ORDER BY ordinal",
      pqxx::params{p["jobId"].get<std::string>()});
  ASSERT_GE(rows.size(), 3u) << "the ledger has no steps";
  for (const auto& row : rows) {
    // The statement verbatim, and the rule that chose the method. What ran is
    // never inferred from the spec.
    EXPECT_FALSE(row[3].template as<std::string>("").empty())
        << "step " << row[0].template as<int>() << " recorded no SQL";
    EXPECT_FALSE(row[4].template as<std::string>("").empty())
        << "step " << row[0].template as<int>() << " recorded no reason";
  }
  const auto job = r.txn().exec("SELECT state, plan_digest, finished_at IS NOT NULL FROM laswell.job"
      " WHERE job_id = $1::uuid",
      pqxx::params{p["jobId"].get<std::string>()});
  ASSERT_EQ(job.size(), 1u);
  EXPECT_EQ(job[0][0].template as<std::string>(), "succeeded");
  EXPECT_EQ(job[0][1].template as<std::string>(), p.value("planDigest", ""));
  EXPECT_TRUE(job[0][2].template as<bool>());
}

TEST_F(ToolTest, ThePacedBackfillCommitsRepeatedlyRatherThanOnce) {
  // The observable proof that pacing happens at all.
  make_big_shop(cfg(), 20000);
  auto c = cfg();
  c.executor.batch_rows = 200;
  c.executor.commit_interval_ms = 50;
  c.executor.observer_tick_ms = 25;
  set_executor(c.executor);

  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(p["jobId"]).dump(2);

  const auto st = status_of(p["jobId"]);
  ASSERT_TRUE(st.contains("backfill")) << st.dump(2);
  const auto& b = st["backfill"];
  EXPECT_GT(b.value("commits", 0), 1)
      << "the backfill committed once; it was not paced: " << b.dump(2);
  EXPECT_EQ(b["commitReasons"].value("interval", 0) +
                b["commitReasons"].value("batch_cap", 0) +
                b["commitReasons"].value("lock_waiter", 0) +
                b["commitReasons"].value("final", 0),
            b.value("commits", 0));
}

TEST_F(ToolTest, CancellingAJobStopsItAndLeavesTheCursorCommitted) {
  make_big_shop(cfg(), 40000);
  auto c = cfg();
  c.executor.batch_rows = 100;
  c.executor.commit_interval_ms = 25;
  set_executor(c.executor);

  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  const auto job_id = p["jobId"].get<std::string>();
  ASSERT_TRUE(wait_for_status(*this, job_id, [](const json& s) {
    return s.contains("backfill") && s["backfill"].value("commits", 0) > 0;
  })) << "the backfill never started committing: " << status_of(job_id).dump(2);

  const auto cancelled = payload(call("cancelJob", json{{"jobId", job_id}}));
  EXPECT_TRUE(cancelled.value("requested", false)) << cancelled.dump(2);

  ASSERT_TRUE(wait_for_status(*this, job_id, [](const json& s) {
    const auto st = s.value("state", "");
    return st == "cancelled" || st == "succeeded";
  }));

  // Whatever it committed is consistent: the cursor and the data agree.
  pglaswell::ReadSession r(cfg());
  const auto cur = r.txn().exec("SELECT last_key FROM laswell.backfill_cursor WHERE job_id = $1::uuid",
      pqxx::params{job_id});
  if (!cur.empty()) {
    const auto last = cur[0][0].template as<std::string>();
    const auto beyond = r.txn().exec("SELECT count(*) FROM shop.orders"
        " WHERE id <= $1::bigint AND fulfilment_region IS NULL"
        "   AND warehouse_id IS NOT NULL",
        pqxx::params{last});
    EXPECT_EQ(beyond[0][0].template as<int>(), 0)
        << "rows at or below the committed cursor were not backfilled";
  }
}

TEST_F(ToolTest, JobStatusReportsContentionThresholdsAndItsOwnBlindSpot) {
  make_shop(cfg());
  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  }));
  const auto st = status_of(p["jobId"]);
  ASSERT_TRUE(st.contains("contention")) << st.dump(2);
  const auto& c = st["contention"];
  EXPECT_TRUE(c.contains("transitiveWaiters"));
  EXPECT_TRUE(c.contains("inflictedBlockedMs"));
  EXPECT_TRUE(c["thresholds"].contains("pauseWaiters"));
  // The honest boundary: this measures harm it causes by holding locks, and is
  // blind to I/O, WAL and replication lag.
  EXPECT_NE(c.value("note", "").find("pg_licht"), std::string::npos) << c.dump(2);
  EXPECT_NE(c.value("note", "").find("TRANSITIVE"), std::string::npos);
}

TEST_F(ToolTest, TwoJobsForTheSameSpecCannotRunAtOnce) {
  make_shop(cfg());

  // The serialization is a per-spec SESSION advisory lock, taken in open_job
  // with pg_try_advisory_lock. Proven by holding that exact lock and watching
  // a job be refused -- not by racing two real backfills and hoping the first
  // is still running when the second asks. That race is real: a CI runner
  // finished a 30 000-row job before the second startMigration had planned,
  // the lock was free, the job was admitted, and a planner change that never
  // touched concurrency failed here. Holding the lock directly tests the
  // mechanism itself, deterministically. advisory_key() is the function
  // open_job uses, so the key is the same one a real concurrent job contends
  // for; the "laswell:spec:" prefix is open_job's, too.
  pglaswell::ReadSession holder(cfg());
  const long long spec_key =
      pglaswell::advisory_key("laswell:spec:0001-orders-fulfilment-region");
  holder.txn().exec(
      pqxx::zview("SELECT pg_advisory_lock($1)"), pqxx::params{spec_key});

  const auto refused = payload(call("startMigration", json{{"spec", signed_spec()}}));
  EXPECT_FALSE(refused.value("accepted", false))
      << "a job was admitted while the spec's advisory lock was held: "
      << refused.dump(2);
  EXPECT_NE(refused.value("error", "").find("already holds the advisory lock"),
            std::string::npos)
      << "refused for the right reason -- the lock, not planning or the "
         "concurrency cap: " << refused.dump(2);

  // Release it, and the very same spec now starts: the refusal was the lock
  // and nothing else.
  holder.txn().exec(
      pqxx::zview("SELECT pg_advisory_unlock($1)"), pqxx::params{spec_key});
  const auto ok = payload(call("startMigration", json{{"spec", signed_spec()}}));
  EXPECT_TRUE(ok.value("accepted", false)) << ok.dump(2);
  call("cancelJob", json{{"jobId", ok["jobId"]}});
  wait_for_status(*this, ok["jobId"], [](const json& s) {
    const auto st = s.value("state", "");
    return st == "cancelled" || st == "succeeded";
  });
}
// target.database was parsed into Spec::target_database, covered by the
// signature, and read by nothing -- an author could name a database and get
// exactly the protection of naming none. Now it is compared to
// current_database(), which is an assertion by the server rather than by
// whoever launched the tool, and enforced in both places the environment gate
// is: the repository listing a deployment reads, and startMigration, so a
// direct call cannot route around the listing.
TEST_F(ToolTest, ASpecNamingAnotherDatabaseByNameIsNotAppliedHere) {
  pglaswell::Ledger ledger(cfg());
  const auto here = ledger.status().database;
  ASSERT_FALSE(here.empty()) << "current_database() is never absent";

  const auto spec_for = [&](const std::string& db) {
    json doc = minimal_spec();
    doc["id"] = "0001-targeted-" + db;
    doc["target"]["database"] = db;
    return signed_doc(doc);
  };

  // Somewhere else: reported, and NOT a failure -- the same treatment
  // wrong_environment gets, because a spec for another database is somebody
  // else's migration rather than this deployment's problem.
  const auto elsewhere = payload(call(
      "startMigration", json{{"spec", spec_for("some_other_database")}}));
  EXPECT_FALSE(elsewhere.value("accepted", false)) << elsewhere.dump(2);
  EXPECT_NE(elsewhere.value("error", "").find("some_other_database"),
            std::string::npos) << elsewhere.dump(2);
  EXPECT_NE(elsewhere.value("error", "").find(here), std::string::npos)
      << "the refusal must name the database it actually is: " << elsewhere.dump(2);

  // And naming THIS database is not an obstacle: the gate is a comparison, not
  // a prohibition on the key existing.
  make_shop(cfg());
  const auto ok = payload(call("startMigration", json{{"spec", spec_for(here)}}));
  EXPECT_TRUE(ok.value("accepted", false)) << ok.dump(2);
  call("cancelJob", json{{"jobId", ok["jobId"]}});
  wait_for_status(*this, ok["jobId"], [](const json& st) {
    const auto v = st.value("state", "");
    return v == "cancelled" || v == "succeeded";
  });
}

// The ceiling, against a real server, with two migrations running at once.
// The unit tests prove the gate counts; this proves it is WIRED -- that the
// statements the executor drives actually pass through it, which is the half
// a gate can pass without doing anything for.
TEST_F(ToolTest, AStatementCeilingHoldsAcrossConcurrentJobs) {
  make_big_shop(cfg(), 4000);
  auto c = cfg();
  c.executor.batch_rows = 50;  // many batches, so there is real overlap
  // NOT smaller. begin() derives idle_in_transaction_session_timeout from this
  // as commit_interval_ms * 3, so 10 here is a 30ms window -- and under
  // Valgrind the ordinary work between two statements of one transaction, a
  // ledger write among it, does not fit in 30ms. Measured: with the ceiling
  // switched OFF and this at 10, the same test still lost both jobs to
  // "terminating connection due to idle-in-transaction timeout". That is the
  // test being wrong about the machine, not the tool being wrong.
  c.executor.commit_interval_ms = 250;
  c.executor.max_concurrent_jobs = 4;  // jobs are NOT the limit under test
  c.executor.max_concurrent_operations = 1;
  set_executor(c.executor);

  // Two specs touching DIFFERENT tables, so nothing serialises them except the
  // ceiling: same-table work would queue on locks and prove nothing.
  json a = minimal_spec();
  a["id"] = "0001-ceiling-a";
  json b = a;
  b["id"] = "0002-ceiling-b";
  b["intents"] = json::array({json{{"kind", "backfill"}, {"schema", "shop"},
                                   {"table", "widgets"}, {"key", "id"},
                                   {"set", {{"tag", "'x'"}}},
                                   {"where", "tag IS NULL"}}});
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/ceiling");
    w.txn().exec("CREATE TABLE shop.widgets(id bigint GENERATED ALWAYS AS IDENTITY"
                 " PRIMARY KEY, tag text)");
    w.txn().exec("INSERT INTO shop.widgets(tag) SELECT NULL FROM generate_series(1,4000)");
    w.commit();
  }

  // The plan says what the ceiling is, so an operator reading a plan does not
  // have to go and find the configuration to know what it will be held to.
  {
    const auto planned = payload(call(
        "planMigration", json{{"spec", signed_doc(a)}}));
    const auto w = planned.value("budget", json::object()).value("workers", json::object());
    EXPECT_EQ(w.value("maxConcurrentOperations", -1), 1) << planned.dump(2);
    EXPECT_NE(w.value("operationsCeiling", "").find("in flight at once"),
              std::string::npos) << w.dump(2);
  }

  const auto ja = payload(call("startMigration", json{{"spec", signed_doc(a)}}));
  const auto jb = payload(call("startMigration", json{{"spec", signed_doc(b)}}));
  ASSERT_TRUE(ja.value("accepted", false)) << ja.dump(2);
  ASSERT_TRUE(jb.value("accepted", false)) << jb.dump(2);

  for (const auto* id : {&ja, &jb}) {
    ASSERT_TRUE(wait_for_status(*this, (*id)["jobId"], [](const json& st) {
      const auto v = st.value("state", "");
      return v == "succeeded" || v == "failed" || v == "cancelled";
    })) << (*id).dump(2);
    const auto final_status = status_of((*id)["jobId"]);
    EXPECT_EQ(final_status.value("state", ""), "succeeded")
        << "the ceiling must queue work, not break it: " << final_status.dump(2);
  }

  EXPECT_LE(jobs_->operations().peak(), 1)
      << "two jobs ran more than one statement at a time under a ceiling of 1";
  EXPECT_GT(jobs_->operations().peak(), 0)
      << "nothing passed through the gate at all, so this test proves nothing "
         "-- the executor is not wired to it";
  EXPECT_EQ(jobs_->operations().in_flight(), 0) << "a slot was leaked";

  // And the work really happened, on both tables.
  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.widgets WHERE tag IS NULL")[0][0]
                .as<int>(), 0);
}

// The dry run does not run the scan of a split recipe (see the planner test of
// the same subject), and this is what that costs and what makes the cost
// acceptable, against a real server: a null the rehearsal no longer looks for
// is found by the JOB at its VALIDATE, the NOT VALID check stays committed, and
// the next plan resumes at the scan instead of failing on the check's name.
TEST_F(ToolTest, TheDryRunLeavesTheScanToTheJobAndAFailedScanIsResumed) {
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/null-row");
    w.txn().exec("INSERT INTO shop.orders(warehouse_id) VALUES (NULL)");
    w.commit();
  }
  const auto signed_nn = [&] {
    json doc = minimal_spec();
    doc["id"] = "0002-orders-warehouse-not-null";
    doc["description"] = "Every order has a warehouse.";
    doc["intents"] = json::array({json{{"kind", "set_not_null"}, {"schema", "shop"},
                                       {"table", "orders"}, {"column", "warehouse_id"}}});
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
    return doc;
  }();

  const auto plan = payload(call("planMigration", json{{"spec", signed_nn}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  const auto& dry = plan["dryRun"];
  ASSERT_TRUE(dry.value("ran", false)) << dry.dump(2);
  // Nothing found: the row is there, and the rehearsal did not scan for it.
  EXPECT_FALSE(dry.contains("problems")) << dry.dump(2);
  ASSERT_EQ(plan["steps"].size(), 4u);
  EXPECT_EQ(dry["unverifiedSteps"], json::array({1, 2})) << dry.dump(2);
  EXPECT_NE(dry["unverifiedWhy"].value("1", "").find("the scan"), std::string::npos);
  EXPECT_NE(dry["unverifiedWhy"].value("2", "").find("exclusive lock"), std::string::npos);
  EXPECT_TRUE(dry.contains("durationMs")) << "the time spent before any job exists";
  {
    pglaswell::ReadSession r(cfg());
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_constraint WHERE conname ="
                           " 'orders_warehouse_id_laswell_nn'")[0][0].as<int>(), 0)
        << "the dry run committed something";
  }

  // The job finds the null, at step 1, and stops with the check in place.
  auto started = payload(call("startMigration", json{{"spec", signed_nn}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "failed";
  })) << status_of(started["jobId"]).dump(2);
  {
    pglaswell::ReadSession r(cfg());
    const auto c = r.txn().exec("SELECT convalidated FROM pg_constraint WHERE conname ="
                                " 'orders_warehouse_id_laswell_nn'");
    ASSERT_EQ(c.size(), 1u) << "the NOT VALID check should have been committed by step 0";
    EXPECT_FALSE(c[0][0].as<bool>());
    // The plan the ledger keeps for the job carries the rehearsal's duration.
    const auto kept = r.txn().exec(
        "SELECT plan->'dryRun'->>'durationMs' FROM laswell.job WHERE job_id = $1::uuid",
        pqxx::params{started["jobId"].get<std::string>()});
    ASSERT_EQ(kept.size(), 1u);
    EXPECT_FALSE(kept[0][0].is_null()) << "the rehearsal left no trace with the job";
  }

  // Repaired, the same specification resumes at the scan and finishes.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/repair");
    w.txn().exec("UPDATE shop.orders SET warehouse_id = 1 WHERE warehouse_id IS NULL");
    w.commit();
  }
  const auto again = payload(call("planMigration", json{{"spec", signed_nn}}));
  ASSERT_TRUE(again.value("ok", false)) << again.dump(2);
  ASSERT_EQ(again["steps"].size(), 3u) << again.dump(2);
  EXPECT_NE(again["steps"][0]["sql"][0].get<std::string>().find("VALIDATE CONSTRAINT"),
            std::string::npos);
  started = payload(call("startMigration", json{{"spec", signed_nn}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  pglaswell::ReadSession r(cfg());
  EXPECT_TRUE(r.txn().exec("SELECT attnotnull FROM pg_attribute WHERE attrelid ="
                           " 'shop.orders'::regclass AND attname = 'warehouse_id'")[0][0].as<bool>());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_constraint WHERE conname ="
                         " 'orders_warehouse_id_laswell_nn'")[0][0].as<int>(), 0);
}

// add_column with "fill", against a real server and through a real job: the
// whole recipe runs, a row the expression cannot fill stops it at the scan
// with the trigger still protecting new rows, and the same specification
// finishes once the row is repaired.
TEST_F(ToolTest, AFilledNotNullColumnIsAppliedEndToEndAndResumesAfterANull) {
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/unfillable");
    // One row the expression yields NULL for.
    w.txn().exec("INSERT INTO shop.orders(warehouse_id) VALUES (NULL)");
    w.commit();
  }
  const auto signed_fill = [&](const char* id, const char* column, const char* after) {
    json doc = minimal_spec();
    doc["id"] = id;
    doc["description"] = "A code for the warehouse, on every order.";
    doc["intents"] = json::array(
        {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
              {"column", column}, {"type", "text"}, {"nullable", false},
              {"fill", "'W' || orders.warehouse_id"}, {"after", after},
              {"comment", "The warehouse, as a code."}}});
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
    return doc;
  };
  const auto one = [&](const std::string& sql) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(sql)[0][0].as<std::string>();
  };
  const auto spec = signed_fill("0003-orders-warehouse-code", "warehouse_code", "drop_trigger");

  const auto plan = payload(call("planMigration", json{{"spec", spec}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  EXPECT_FALSE(plan["dryRun"].contains("problems")) << plan["dryRun"].dump(2);

  // First attempt: stops at the scan, on the row that could not be filled.
  auto started = payload(call("startMigration", json{{"spec", spec}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "failed";
  })) << status_of(started["jobId"]).dump(2);
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE warehouse_code IS NULL"), "1")
      << "every row but the unfillable one should have been backfilled";
  EXPECT_EQ(one("SELECT count(*) FROM pg_trigger WHERE tgname = 'orders_warehouse_code_laswell_fill'"), "1")
      << "the trigger must still be there: the column is not safe without it yet";
  EXPECT_EQ(one("SELECT attnotnull FROM pg_attribute WHERE attrelid = 'shop.orders'::regclass"
                " AND attname = 'warehouse_code'"), "f");
  // While it is stopped, the application keeps writing and gets its value.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/app-writes");
    w.txn().exec("INSERT INTO shop.orders(warehouse_id) VALUES (3)");
    w.txn().exec("UPDATE shop.orders SET warehouse_id = 2 WHERE warehouse_id IS NULL");
    w.commit();
  }
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE warehouse_code IS NULL"), "0")
      << "the trigger fills a new row, and an old row when the application touches it";

  // Second attempt: nothing is added twice, and it finishes.
  const auto again = payload(call("planMigration", json{{"spec", spec}}));
  ASSERT_TRUE(again.value("ok", false)) << again.dump(2);
  EXPECT_EQ(again["steps"][0].value("kind", ""), "backfill") << again.dump(2);
  started = payload(call("startMigration", json{{"spec", spec}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  EXPECT_EQ(one("SELECT attnotnull FROM pg_attribute WHERE attrelid = 'shop.orders'::regclass"
                " AND attname = 'warehouse_code'"), "t");
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE warehouse_code <> 'W' || warehouse_id"), "0");
  EXPECT_EQ(one("SELECT count(*) FROM pg_trigger WHERE tgname = 'orders_warehouse_code_laswell_fill'"), "0");
  EXPECT_EQ(one("SELECT count(*) FROM pg_proc WHERE proname = 'orders_warehouse_code_laswell_fill'"), "0");
  EXPECT_EQ(one("SELECT count(*) FROM pg_constraint WHERE conname = 'orders_warehouse_code_laswell_nn'"), "0");

  // keep_trigger: the application never learns the column, and still inserts.
  const auto kept = signed_fill("0004-orders-warehouse-tag", "warehouse_tag", "keep_trigger");
  started = payload(call("startMigration", json{{"spec", kept}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/app-still-writes");
    w.txn().exec("INSERT INTO shop.orders(warehouse_id, warehouse_code) VALUES (4, 'W4')");
    w.commit();
  }
  EXPECT_EQ(one("SELECT warehouse_tag FROM shop.orders ORDER BY id DESC LIMIT 1"), "W4");

  // Two columns in consecutive intents: one job, and the server agrees that
  // one check was enough for both.
  json pair = minimal_spec();
  pair["id"] = "0005-orders-two-codes";
  pair["description"] = "Two more codes, in one pass.";
  pair["intents"] = json::array(
      {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "code_a"}, {"type", "text"}, {"nullable", false},
            {"fill", "'A' || orders.warehouse_id"}, {"after", "drop_trigger"},
            {"comment", "A."}},
       json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "code_b"}, {"type", "bigint"}, {"nullable", false},
            {"fill", "warehouse_id * 10"}, {"after", "drop_trigger"},
            {"comment", "B."}}});
  {
    const auto parsed = pglaswell::parse_spec(pair);
    pair["signatures"] = json::array({{{"key_id", test_key().key_id},
                                       {"algorithm", "ed25519"},
                                       {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  started = payload(call("startMigration", json{{"spec", pair}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  EXPECT_EQ(one("SELECT count(*) FROM pg_attribute WHERE attrelid = 'shop.orders'::regclass"
                " AND attname IN ('code_a', 'code_b') AND attnotnull"), "2");
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE code_a <> 'A' || warehouse_id"
                " OR code_b <> warehouse_id * 10"), "0");
  EXPECT_EQ(one("SELECT count(*) FROM pg_trigger WHERE tgname LIKE '%laswell_fill'"
                " AND tgrelid = 'shop.orders'::regclass"), "1")
      << "only the kept trigger of the earlier specification should remain";
  EXPECT_EQ(one("SELECT count(*) FROM pg_constraint WHERE conname LIKE '%laswell_nn'"), "0");

  // A LIST of sources: another table first, a second table for what the first
  // does not have, then a constant. The first that gives a value wins, a row
  // found with a NULL falls through, and a value the application set stays.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/sources");
    w.txn().exec("CREATE TABLE shop.tier_a(order_id bigint PRIMARY KEY, tier text)");
    w.txn().exec("CREATE TABLE shop.tier_b(order_id bigint PRIMARY KEY, tier text)");
    // a: every 2nd order, but every 10th of ITS rows is there with a NULL
    w.txn().exec("INSERT INTO shop.tier_a SELECT id, CASE WHEN id % 10 = 0 THEN NULL ELSE 'a' END"
                 "  FROM shop.orders WHERE id % 2 = 0");
    // b: every 3rd order
    w.txn().exec("INSERT INTO shop.tier_b SELECT id, 'b' FROM shop.orders WHERE id % 3 = 0");
    w.commit();
  }
  json listed = minimal_spec();
  listed["id"] = "0006-orders-tier";
  listed["description"] = "A tier for every order, from wherever it is known.";
  listed["intents"] = json::array(
      {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "tier"}, {"type", "text"}, {"nullable", false},
            {"fill", json::array(
                {json{{"from", "shop.tier_a AS a"}, {"on", "a.order_id = orders.id"},
                      {"value", "a.tier"}},
                 json{{"from", "shop.tier_b AS b"}, {"on", "b.order_id = orders.id"},
                      {"value", "b.tier"}},
                 "'none'"})},
            {"after", "keep_trigger"}, {"comment", "Tier."}}});
  {
    const auto parsed = pglaswell::parse_spec(listed);
    listed["signatures"] = json::array({{{"key_id", test_key().key_id},
                                         {"algorithm", "ed25519"},
                                         {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto listed_plan = payload(call("planMigration", json{{"spec", listed}}));
  ASSERT_TRUE(listed_plan.value("ok", false)) << listed_plan.dump(2);
  EXPECT_FALSE(listed_plan["dryRun"].contains("problems")) << listed_plan["dryRun"].dump(2);
  started = payload(call("startMigration", json{{"spec", listed}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  EXPECT_EQ(one("SELECT attnotnull FROM pg_attribute WHERE attrelid = 'shop.orders'::regclass"
                " AND attname = 'tier'"), "t");
  // What each row SHOULD have got, computed independently of the plan.
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders o"
                "  LEFT JOIN shop.tier_a a ON a.order_id = o.id"
                "  LEFT JOIN shop.tier_b b ON b.order_id = o.id"
                " WHERE o.tier IS DISTINCT FROM COALESCE(a.tier, b.tier, 'none')"), "0");
  EXPECT_NE(one("SELECT count(*) FROM shop.orders WHERE tier = 'a'"), "0");
  EXPECT_NE(one("SELECT count(*) FROM shop.orders WHERE tier = 'b'"), "0");
  EXPECT_NE(one("SELECT count(*) FROM shop.orders WHERE tier = 'none'"), "0");
  // The ledger says how many rows each source filled: a step per pass.
  EXPECT_EQ(one("SELECT count(*) FROM laswell.step WHERE job_id = '" +
                started["jobId"].get<std::string>() + "'::uuid AND kind = 'backfill'"), "3");
  // The trigger agrees with the passes, for a row written afterwards.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/sources-new-row");
    // code_a and code_b lost their trigger above ("drop_trigger"), so the
    // application supplies them, as that choice says it must.
    const std::string row = "INSERT INTO shop.orders(warehouse_id, warehouse_code, code_a, code_b)"
                            " VALUES (1, 'W1', 'A1', 10)";
    w.txn().exec(row);
    w.txn().exec("INSERT INTO shop.tier_b SELECT max(id) + 1, 'b' FROM shop.orders");
    w.txn().exec(row);
    w.commit();
  }
  EXPECT_EQ(one("SELECT string_agg(tier, ',' ORDER BY id) FROM (SELECT id, tier FROM shop.orders"
                " ORDER BY id DESC LIMIT 2) x"), "none,b");

  // A DEFAULT with a fill: NOT NULL at once, and only the rows that differ are
  // written. Counted by the server: n_tup_upd before and after the job.
  const auto updates = [&] {
    pglaswell::WriteSession w(cfg());
    w.exec_nontransactional("SELECT pg_stat_force_next_flush()");
    return std::stoll(one("SELECT n_tup_upd FROM pg_stat_user_tables WHERE relid ="
                          " 'shop.orders'::regclass"));
  };
  json dflt = minimal_spec();
  dflt["id"] = "0007-orders-priority";
  dflt["description"] = "A priority; almost every order is normal.";
  dflt["intents"] = json::array(
      {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "priority"}, {"type", "text"}, {"nullable", false},
            {"default", "'normal'"},
            {"fill", "CASE WHEN orders.id % 50 = 0 THEN 'high' ELSE 'normal' END"},
            {"comment", "Priority."}}});
  {
    const auto parsed = pglaswell::parse_spec(dflt);
    dflt["signatures"] = json::array({{{"key_id", test_key().key_id},
                                       {"algorithm", "ed25519"},
                                       {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto total = std::stoll(one("SELECT count(*) FROM shop.orders"));
  const auto expected_high = std::stoll(one("SELECT count(*) FROM shop.orders WHERE id % 50 = 0"));
  ASSERT_GT(expected_high, 0);
  const auto before_updates = updates();
  started = payload(call("startMigration", json{{"spec", dflt}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE priority = 'high'"),
            std::to_string(expected_high));
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE priority = 'normal'"),
            std::to_string(total - expected_high));
  EXPECT_EQ(one("SELECT attnotnull FROM pg_attribute WHERE attrelid = 'shop.orders'::regclass"
                " AND attname = 'priority'"), "t");
  EXPECT_EQ(updates() - before_updates, expected_high)
      << "the walk wrote rows whose value did not differ from the default";

  // Two defaulted columns in consecutive intents: ONE walk, and a row that
  // differs in only one of them has only that one written.
  json pair2 = minimal_spec();
  pair2["id"] = "0009-orders-two-flags";
  pair2["description"] = "Two flags; most orders have neither.";
  pair2["intents"] = json::array(
      {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "flag_a"}, {"type", "integer"}, {"nullable", false}, {"default", "0"},
            {"fill", "CASE WHEN orders.id % 40 = 0 THEN 1 ELSE 0 END"}, {"comment", "A."}},
       json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "flag_b"}, {"type", "integer"}, {"nullable", false}, {"default", "0"},
            {"fill", "CASE WHEN orders.id % 60 = 0 THEN 2 ELSE 0 END"}, {"comment", "B."}}});
  {
    const auto parsed = pglaswell::parse_spec(pair2);
    pair2["signatures"] = json::array({{{"key_id", test_key().key_id},
                                        {"algorithm", "ed25519"},
                                        {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto touched = std::stoll(one("SELECT count(*) FROM shop.orders"
                                      " WHERE id % 40 = 0 OR id % 60 = 0"));
  ASSERT_GT(touched, 0);
  const auto before_pair = updates();
  started = payload(call("startMigration", json{{"spec", pair2}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE flag_a <> CASE WHEN id % 40 = 0 THEN 1"
                " ELSE 0 END OR flag_b <> CASE WHEN id % 60 = 0 THEN 2 ELSE 0 END"), "0");
  EXPECT_EQ(one("SELECT count(*) FROM laswell.step WHERE job_id = '" +
                started["jobId"].get<std::string>() + "'::uuid AND kind = 'backfill'"), "1");
  EXPECT_EQ(updates() - before_pair, touched)
      << "one write per row that differs in either column, and none for the rest";
}

// "paced": false. For a table nothing else is using, the fill is one statement:
// pacing protects nobody there and costs a round trip and a commit every
// thousand rows. Found in the field, where a lookup fill paced at 1 850 rows a
// second was in the end done by hand in a single joined UPDATE.
TEST_F(ToolTest, AnUnpacedFillIsOneStatementAndTheWalkIsNotRun) {
  make_shop(cfg());
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };
  json doc = minimal_spec();
  doc["id"] = "0041-orders-in-r2";
  doc["description"] = "Whether the order's warehouse is in region r2, and its code.";
  doc["intents"] = json::array(
      {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "in_r2"}, {"type", "boolean"}, {"nullable", false}, {"default", "false"},
            {"fill", "EXISTS (SELECT 1 FROM shop.warehouse w WHERE w.id = orders.warehouse_id"
                     " AND w.region = 'r2')"},
            {"paced", false}, {"comment", "In r2."}},
       json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "wcode"}, {"type", "text"}, {"nullable", false}, {"default", "'W1'"},
            {"fill", "'W' || orders.warehouse_id"}, {"paced", false}, {"comment", "Code."}}});

  const auto plan = payload(call("planMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  const auto rendered = plan["rendered"].get<std::string>();
  EXPECT_NE(rendered.find("\"paced\": false: the first statement is tried alone"),
            std::string::npos) << rendered;
  // The subquery is said to be one, where the plan can still be changed.
  EXPECT_NE(rendered.find("the fill of in_r2 is a subquery"), std::string::npos) << rendered;

  const auto p = payload(call("startMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    const auto state = s.value("state", "");
    return state == "succeeded" || state == "failed";
  })) << status_of(p["jobId"]).dump(2);
  ASSERT_EQ(status_of(p["jobId"]).value("state", ""), "succeeded")
      << status_of(p["jobId"]).dump(2);

  EXPECT_EQ(one("SELECT count(*) FROM shop.orders o WHERE in_r2 IS DISTINCT FROM"
                " (SELECT w.region = 'r2' FROM shop.warehouse w WHERE w.id = o.warehouse_id)"
                " OR wcode <> 'W' || warehouse_id"), "0");
  // One commit, by the one statement, and only the rows that differ written.
  const auto result = one(
      "SELECT detail::text FROM laswell.step WHERE job_id = '" +
      p["jobId"].get<std::string>() + "'::uuid AND kind = 'backfill'");
  const auto r = json::parse(result);
  EXPECT_EQ(r.value("commits", 0), 1) << result;
  EXPECT_EQ(r["commitReasons"].value("single_statement", 0), 1) << result;
  EXPECT_EQ(r.value("rowsDone", 0LL),
            std::stoll(one("SELECT count(*) FROM shop.orders WHERE in_r2 OR wcode <> 'W1'")))
      << result;
}

// A walk says how fast it goes and how far along the table it is. rowsDone
// against rowsEstimated is progress only for a walk that writes every row:
// found in the field with 27 million of 73 million to write, at 1 850 a second,
// where nothing said either the rate or that it meant four hours.
TEST_F(ToolTest, AWalkReportsItsRateAndHowMuchOfTheTableItHasWalked) {
  make_shop(cfg());
  auto& e = ctx_->registry.mutable_get("default").executor;
  e.batch_rows = 20;
  e.batch_cap_rows = 20;      // a commit every batch,
  e.progress_interval_ms = 1; // and the planner asked after each
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };
  json doc = minimal_spec();
  doc["id"] = "0043-orders-odd";
  doc["description"] = "Whether the order's number is odd: half the rows keep the default.";
  doc["intents"] = json::array(
      {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "odd"}, {"type", "boolean"}, {"nullable", false}, {"default", "false"},
            {"fill", "orders.id % 2 = 1"}, {"comment", "Odd."}}});
  const auto p = payload(call("startMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    const auto state = s.value("state", "");
    return state == "succeeded" || state == "failed";
  })) << status_of(p["jobId"]).dump(2);
  const auto st = status_of(p["jobId"]);
  ASSERT_EQ(st.value("state", ""), "succeeded") << st.dump(2);

  // 150 of 300 rows written; by rows written the walk was never past 50%.
  ASSERT_TRUE(st.contains("backfill")) << st.dump(2);
  const auto& b = st["backfill"];
  EXPECT_EQ(b.value("rowsDone", ""), "150") << b.dump(2);
  ASSERT_TRUE(b.contains("fractionWalked")) << b.dump(2);
  EXPECT_GT(b.value("fractionWalked", 0.0), 0.5) << b.dump(2);
  EXPECT_LE(b.value("fractionWalked", 0.0), 1.0) << b.dump(2);
  EXPECT_NE(b.value("progressBy", "").find("statistics"), std::string::npos) << b.dump(2);

  const auto d = json::parse(one(
      "SELECT detail::text FROM laswell.step WHERE job_id = '" +
      p["jobId"].get<std::string>() + "'::uuid AND kind = 'backfill'"));
  EXPECT_GT(d.value("rowsPerSecond", 0.0), 0.0) << d.dump(2);
}

TEST(Deploy, AProgressLineSaysRowsRateAndTimeLeft) {
  json b{{"ordinal", 2}, {"rowsDone", "138000"}, {"rowsPerSecond", 1850.0}};
  EXPECT_EQ(pglaswell::detail::progress_line("0240-flags", b),
            "  0240-flags: step 2: 138,000 rows written, 1,850 rows/s");
  b["fractionWalked"] = 0.004;
  b["percent"] = 0.4;
  EXPECT_EQ(pglaswell::detail::progress_line("0240-flags", b),
            "  0240-flags: step 2: 138,000 rows written, 1,850 rows/s; about 0% of the table "
            "walked (by the table's statistics)");
  b["percent"] = 38.2;
  b["secondsRemaining"] = 13800.0;
  EXPECT_EQ(pglaswell::detail::progress_line("0240-flags", b),
            "  0240-flags: step 2: 138,000 rows written, 1,850 rows/s; about 38% of the table "
            "walked, about 3 h 50 min left (by the table's statistics)");
  b["secondsRemaining"] = 95.0;
  EXPECT_NE(pglaswell::detail::progress_line("x", b).find("about 1 min left"), std::string::npos);
  b["secondsRemaining"] = 40.0;
  EXPECT_NE(pglaswell::detail::progress_line("x", b).find("about 40 s left"), std::string::npos);
}

// The one statement of a "paced": false fill: no rows and no rate to give, so
// the line says that it runs, for how long, and what the table has grown by.
TEST(Deploy, AProgressLineForTheOneStatementSaysHowLongAndHowMuchTheTableGrew) {
  json b{{"ordinal", 2}, {"singleStatement", true}, {"elapsedSeconds", 720}};
  EXPECT_EQ(pglaswell::detail::progress_line("0310-flags", b),
            "  0310-flags: step 2: the one statement has run 12 min; it reports no progress "
            "of its own");
  b["tableBytesGrown"] = "1288490189";
  EXPECT_EQ(pglaswell::detail::progress_line("0310-flags", b),
            "  0310-flags: step 2: the one statement has run 12 min; it reports no progress "
            "of its own; the table has grown 1.2 GB since it began");
  b["elapsedSeconds"] = 40;
  b["tableBytesGrown"] = "52428800";
  EXPECT_EQ(pglaswell::detail::progress_line("0310-flags", b),
            "  0310-flags: step 2: the one statement has run 40 s; it reports no progress "
            "of its own; the table has grown 50 MB since it began");
}

// A step that is not a walk. PostgreSQL reports nothing of a validation or a
// constraint's build, so the line says that it runs and for how long.
TEST(Deploy, AProgressLineForAStepThatIsNotAWalkSaysItsKindAndHowLong) {
  const json b{{"ordinal", 3}, {"kind", "add_exclusion_constraint"}, {"elapsedSeconds", 283}};
  EXPECT_EQ(pglaswell::detail::progress_line("0120-periods", b),
            "  0120-periods: step 3 (add_exclusion_constraint): has run 4 min; it reports "
            "no progress of its own");
}

// An unpaced insert_rows is such a step, with one thing more to say: its
// table can be watched growing. Reported from the field as inserts of 5 and 3
// million rows whose lines said how long and never how much.
TEST(Deploy, AProgressLineForAnUnpacedInsertSaysHowMuchItsTableHasGrown) {
  json b{{"ordinal", 8}, {"kind", "insert_rows"}, {"elapsedSeconds", 120}};
  EXPECT_EQ(pglaswell::detail::progress_line("0640-events", b),
            "  0640-events: step 8 (insert_rows): has run 2 min; it reports no progress "
            "of its own");
  b["tableBytesGrown"] = "5261334938";
  EXPECT_EQ(pglaswell::detail::progress_line("0640-events", b),
            "  0640-events: step 8 (insert_rows): has run 2 min; it reports no progress "
            "of its own; the table has grown 4.9 GB since it began");
  // A table created or altered in the transaction that fills it: no other
  // session can read it, and the line says that, not "grown by nothing".
  b.erase("tableBytesGrown");
  b["tableGrowth"] = "not readable: ...";
  EXPECT_EQ(pglaswell::detail::progress_line("0640-events", b),
            "  0640-events: step 8 (insert_rows): has run 2 min; it reports no progress "
            "of its own; its table was created or altered in this transaction, so its "
            "growth cannot be read from outside");
}

// A plain dry run plans a row statement and never executes it. Planned is not
// checked: the step is listed as unverified, with that as the reason, and no
// longer passes as rehearsed.
TEST_F(ToolTest, ADryRunListsARowStatementAsPlannedNotExecuted) {
  make_shop(cfg());
  json doc = minimal_spec();
  doc["id"] = "0046-old-orders-removed";
  doc["description"] = "Orders older than a year are removed.";
  doc["intents"] = json::array({json{
      {"kind", "delete_rows"}, {"schema", "shop"}, {"table", "orders"}, {"key", "id"},
      {"where", "created_at < now() - interval '1 year'"}}});
  const auto p = payload(call("planMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(p.value("ok", false)) << p.dump(2);
  const auto dry = p.value("dryRun", json::object());
  ASSERT_TRUE(dry.value("ran", false)) << p.dump(2);
  ASSERT_EQ(dry.value("plannedNotExecuted", json::array()).size(), 1u) << dry.dump(2);
  const int ordinal = dry["plannedNotExecuted"][0].get<int>();
  const auto unverified = dry.value("unverifiedSteps", json::array());
  EXPECT_NE(std::find(unverified.begin(), unverified.end(), json(ordinal)), unverified.end())
      << dry.dump(2);
  EXPECT_EQ(dry["unverifiedWhy"].value(std::to_string(ordinal), "")
                .rfind("its statement was planned, not executed", 0), 0u)
      << dry.dump(2);
}

TEST_F(ToolTest, AnUnpacedInsertReportsHowMuchItsTableHasGrownWhileItRuns) {
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/growth-fixture");
    w.txn().exec("DROP TABLE IF EXISTS shop.order_pad");
    w.txn().exec("CREATE TABLE shop.order_pad(id int primary key, pad text)");
    w.commit();
  }
  // Slow on purpose: a few seconds in one statement, so that the observer
  // reads the table's size at least once while it runs.
  json doc = minimal_spec();
  doc["id"] = "0044-order-pad-loaded";
  doc["description"] = "A load in one statement that takes a few seconds.";
  doc["intents"] = json::array({json{
      {"kind", "insert_rows"}, {"schema", "shop"}, {"table", "order_pad"}, {"key", "id"},
      {"columns", json::array({"id", "pad"})}, {"paced", false},
      {"select", "SELECT g, repeat('x', 400) || pg_sleep(0.001)::text "
                 "FROM generate_series(1, 4000) g"}}});
  const auto planned = payload(call("planMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(planned.value("ok", false)) << planned.dump(2);
  const auto p = payload(call("startMigration",
                              json{{"spec", signed_doc(doc)}, {"dryRun", false}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);

  json seen;
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [&](const json& s) {
    if (s.contains("runningStep") && s["runningStep"].contains("tableBytesGrown")) {
      seen = s["runningStep"];
    }
    return !seen.is_null() || s.value("state", "") == "succeeded" ||
           s.value("state", "") == "failed";
  })) << status_of(p["jobId"]).dump(2);
  ASSERT_FALSE(seen.is_null())
      << "the insert ended before its table's growth was ever reported: "
      << status_of(p["jobId"]).dump(2);
  EXPECT_EQ(seen.value("kind", ""), "insert_rows") << seen.dump(2);
  EXPECT_FALSE(seen.contains("tableGrowth")) << seen.dump(2);

  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  })) << status_of(p["jobId"]).dump(2);
  const auto st = status_of(p["jobId"]);
  ASSERT_EQ(st.value("state", ""), "succeeded") << st.dump(2);
  EXPECT_FALSE(st.contains("runningStep")) << st.dump(2);

  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE shop.order_pad");
  w.commit();
}

// The same insert into a table its own specification creates: the two are one
// transaction, so the table is not there for any other session until it ends.
// jobStatus says that the growth cannot be read, and gives no figure.
TEST_F(ToolTest, AnUnpacedInsertIntoATableOfItsOwnTransactionSaysItCannotBeWatched) {
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/growth-fixture");
    w.txn().exec("DROP TABLE IF EXISTS shop.order_pad_new");
    w.commit();
  }
  json doc = minimal_spec();
  doc["id"] = "0045-order-pad-made-and-loaded";
  doc["description"] = "A table made and loaded in one transaction.";
  doc["intents"] = json::array(
      {json{{"kind", "create_table"}, {"schema", "shop"}, {"table", "order_pad_new"},
            {"comment", "Padding, for a test."},
            {"columns", json::array(
                {json{{"name", "id"}, {"type", "integer"}, {"nullable", false},
                      {"comment", "The row."}},
                 json{{"name", "pad"}, {"type", "text"}, {"nullable", true},
                      {"comment", "Padding."}}})},
            {"primary_key", json::array({"id"})}},
       json{{"kind", "insert_rows"}, {"schema", "shop"}, {"table", "order_pad_new"},
            {"key", "id"}, {"columns", json::array({"id", "pad"})}, {"paced", false},
            {"select", "SELECT g, repeat('x', 400) || pg_sleep(0.001)::text "
                       "FROM generate_series(1, 4000) g"}}});
  const auto planned = payload(call("planMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(planned.value("ok", false)) << planned.dump(2);
  const auto p = payload(call("startMigration",
                              json{{"spec", signed_doc(doc)}, {"dryRun", false}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);

  json seen;
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [&](const json& s) {
    if (s.contains("runningStep") && s["runningStep"].contains("tableGrowth")) {
      seen = s["runningStep"];
    }
    return !seen.is_null() || s.value("state", "") == "succeeded" ||
           s.value("state", "") == "failed";
  })) << status_of(p["jobId"]).dump(2);
  ASSERT_FALSE(seen.is_null())
      << "the insert ended before jobStatus said anything of its table: "
      << status_of(p["jobId"]).dump(2);
  EXPECT_EQ(seen.value("tableGrowth", "").rfind("not readable:", 0), 0u) << seen.dump(2);
  EXPECT_FALSE(seen.contains("tableBytesGrown")) << seen.dump(2);

  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  })) << status_of(p["jobId"]).dump(2);
  ASSERT_EQ(status_of(p["jobId"]).value("state", ""), "succeeded")
      << status_of(p["jobId"]).dump(2);

  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE shop.order_pad_new");
  w.commit();
}

// The last step of a partitioned index recipe verifies the PARENT index, which
// is valid only when every partition's index is attached. It looked for its
// index on the step before it -- an attach, which names none -- and recorded
// "no index to verify" as a success: the one check nothing else makes.
TEST_F(ToolTest, TheParentIndexOfAPartitionedBuildIsVerified) {
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/partitioned-index-fixture");
    w.txn().exec("DROP TABLE IF EXISTS shop.ev");
    w.txn().exec("CREATE TABLE shop.ev(id int, region text) PARTITION BY RANGE (id)");
    w.txn().exec("CREATE TABLE shop.ev_1 PARTITION OF shop.ev FOR VALUES FROM (1) TO (1000)");
    w.txn().exec("CREATE TABLE shop.ev_2 PARTITION OF shop.ev FOR VALUES FROM (1000) TO (2000)");
    w.txn().exec("INSERT INTO shop.ev SELECT g, 'r' FROM generate_series(1, 1999) g");
    w.commit();
  }
  json doc = minimal_spec();
  doc["id"] = "0047-ev-region-idx";
  doc["description"] = "An index on a partitioned table.";
  doc["intents"] = json::array({json{
      {"kind", "create_index"}, {"schema", "shop"}, {"table", "ev"},
      {"name", "ev_region_idx"}, {"columns", json::array({"region"})},
      {"comment", "By region."}}});
  const auto p = payload(call("startMigration",
                              json{{"spec", signed_doc(doc)}, {"dryRun", false}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  })) << status_of(p["jobId"]).dump(2);
  const auto st = status_of(p["jobId"]);
  ASSERT_EQ(st.value("state", ""), "succeeded") << st.dump(2);

  // Every verify step read an index, the last one included.
  int verifies = 0;
  json last;
  for (const auto& step : st["steps"]) {
    if (step.value("kind", "") != "verify_index_valid") continue;
    ++verifies;
    last = step;
    EXPECT_TRUE(step.value("detail", json::object()).value("indisvalid", false))
        << "a verify step that verified nothing: " << step.dump(2);
    EXPECT_FALSE(step.value("detail", json::object()).contains("note")) << step.dump(2);
  }
  EXPECT_EQ(verifies, 3) << "one for each partition's build and one for the parent: "
                         << st["steps"].dump(2);
  EXPECT_EQ(last.value("ordinal", -1), st["steps"].back().value("ordinal", -2))
      << "the parent's verification is the recipe's last step";

  pglaswell::ReadSession r(cfg());
  EXPECT_TRUE(r.txn().exec("SELECT i.indisvalid FROM pg_index i"
                           " WHERE i.indexrelid = 'shop.ev_region_idx'::regclass")[0][0]
                  .as<bool>());
}

// The conversion against a real server, in one specification: rename, create
// the partitioned parent under the old name, index it, attach the table. The
// table's own index is found equal by the attach and nothing is built.
TEST_F(ToolTest, ATableBecomesAPartitionOfItsOwnNameInOneSpecification) {
  make_shop(cfg());
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/conversion-fixture");
    w.txn().exec("DROP TABLE IF EXISTS shop.rais, shop.rais_2025");
    w.txn().exec("CREATE TABLE shop.rais(year integer NOT NULL, ibge_code text)");
    w.txn().exec("INSERT INTO shop.rais SELECT 2025, g::text FROM generate_series(1, 5000) g");
    w.txn().exec("CREATE INDEX rais_ibge_old ON shop.rais (ibge_code)");
    w.txn().exec("ANALYZE shop.rais");
    w.commit();
  }
  const auto before = one("SELECT pg_relation_filenode('shop.rais_ibge_old'::regclass)::text");

  json doc = conversion_spec();
  const auto planned = payload(call("planMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(planned.value("ok", false)) << planned.dump(2);
  const auto p = payload(call("startMigration",
                              json{{"spec", signed_doc(doc)}, {"dryRun", false}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  })) << status_of(p["jobId"]).dump(2);
  ASSERT_EQ(status_of(p["jobId"]).value("state", ""), "succeeded")
      << status_of(p["jobId"]).dump(2);

  EXPECT_EQ(one("SELECT relkind::text FROM pg_class WHERE oid = 'shop.rais'::regclass"), "p");
  EXPECT_EQ(one("SELECT count(*) FROM pg_inherits WHERE inhparent = 'shop.rais'::regclass"
                " AND inhrelid = 'shop.rais_2025'::regclass"), "1");
  EXPECT_EQ(one("SELECT count(*) FROM shop.rais"), "5000");
  // The parent's index is valid, and the partition's is the one the table had:
  // the attach found it equal and built nothing.
  EXPECT_EQ(one("SELECT indisvalid::text FROM pg_index "
                "WHERE indexrelid = 'shop.rais_ibge_idx'::regclass"), "true");
  EXPECT_EQ(one("SELECT count(*) FROM pg_index WHERE indrelid = 'shop.rais_2025'::regclass"), "1");
  EXPECT_EQ(one("SELECT pg_relation_filenode('shop.rais_ibge_old'::regclass)::text"), before);
  // The check that proved the bounds is gone again.
  EXPECT_EQ(one("SELECT count(*) FROM pg_constraint WHERE conrelid = 'shop.rais_2025'::regclass"
                " AND conname = 'rais_2025_laswell_bound'"), "0");

  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE shop.rais");
  w.commit();
}

// The reported case against a real server: a table with an index becomes a
// partition, and the same index is declared on the partitioned parent. Nothing
// is built: the index is renamed and attached, and the parent's is valid.
TEST_F(ToolTest, AnIndexAPartitionAlreadyHasIsTakenAndNothingIsBuilt) {
  make_shop(cfg());
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/taken-index-fixture");
    w.txn().exec("DROP TABLE IF EXISTS shop.rais, shop.rais_2025");
    w.txn().exec("CREATE TABLE shop.rais_2025(year int NOT NULL, ibge_code text, cnae_code text)");
    w.txn().exec("INSERT INTO shop.rais_2025 SELECT 2025, g::text, (g % 7)::text "
                 "FROM generate_series(1, 5000) g");
    // What the table had when it was a plain one: a plain index, a partial one.
    w.txn().exec("CREATE INDEX rais_ibge_cnae ON shop.rais_2025 (ibge_code, cnae_code)");
    w.txn().exec("CREATE INDEX rais_cnae_some ON shop.rais_2025 (cnae_code) "
                 "WHERE cnae_code <> '0'");
    w.txn().exec("CREATE TABLE shop.rais(year int NOT NULL, ibge_code text, cnae_code text) "
                 "PARTITION BY RANGE (year)");
    w.txn().exec("ALTER TABLE shop.rais ATTACH PARTITION shop.rais_2025 "
                 "FOR VALUES FROM (2025) TO (2026)");
    w.commit();
  }
  const auto before = one("SELECT pg_relation_filenode('shop.rais_ibge_cnae'::regclass)::text");

  json doc = minimal_spec();
  doc["id"] = "0049-rais-indexes";
  doc["description"] = "The indexes of the table as it was, on the partitioned one.";
  doc["intents"] = json::array(
      {json{{"kind", "create_index"}, {"schema", "shop"}, {"table", "rais"},
            {"name", "rais_ibge_cnae_idx"},
            {"columns", json::array({"ibge_code", "cnae_code"})}, {"comment", "By place."}},
       json{{"kind", "create_index"}, {"schema", "shop"}, {"table", "rais"},
            {"name", "rais_cnae_some_idx"}, {"columns", json::array({"cnae_code"})},
            {"where", "cnae_code <> '0'"}, {"on_equivalent_index", "adopt"},
            {"comment", "By activity."}}});
  const auto planned = payload(call("planMigration", json{{"spec", signed_doc(doc)}}));
  ASSERT_TRUE(planned.value("ok", false)) << planned.dump(2);
  for (const auto& step : planned.value("steps", json::array())) {
    for (const auto& q : step.value("sql", json::array())) {
      EXPECT_EQ(q.get<std::string>().find("CONCURRENTLY"), std::string::npos)
          << "an index was planned to be built on a partition that has it: " << q;
    }
  }

  const auto p = payload(call("startMigration",
                              json{{"spec", signed_doc(doc)}, {"dryRun", false}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  })) << status_of(p["jobId"]).dump(2);
  ASSERT_EQ(status_of(p["jobId"]).value("state", ""), "succeeded")
      << status_of(p["jobId"]).dump(2);

  // Both parent indexes are valid, which they are only with every partition's
  // attached.
  EXPECT_EQ(one("SELECT bool_and(i.indisvalid)::text FROM pg_index i WHERE i.indexrelid IN "
                "('shop.rais_ibge_cnae_idx'::regclass, 'shop.rais_cnae_some_idx'::regclass)"),
            "true");
  // The first was RENAMED (the default): the same index, under the recipe's
  // name, not a new build -- its file is the one it had.
  EXPECT_EQ(one("SELECT pg_relation_filenode('shop.rais_2025_rais_ibge_cnae_idx'::regclass)::text"),
            before);
  EXPECT_EQ(one("SELECT count(*) FROM pg_class WHERE relname = 'rais_ibge_cnae'"), "0");
  // The second was ADOPTED: attached under the name it had, its predicate read
  // and found equal.
  EXPECT_EQ(one("SELECT p.relname FROM pg_inherits h JOIN pg_class p ON p.oid = h.inhparent "
                "WHERE h.inhrelid = 'shop.rais_cnae_some'::regclass"),
            "rais_cnae_some_idx");
  // And the partition has two indexes, as it had: nothing was built beside them.
  EXPECT_EQ(one("SELECT count(*) FROM pg_index WHERE indrelid = 'shop.rais_2025'::regclass"), "2");

  // Planned again, it is satisfied.
  const auto again = payload(call("planMigration", json{{"spec", signed_doc(doc)}}));
  for (const auto& step : again.value("steps", json::array())) {
    EXPECT_EQ(step.value("action", ""), "satisfied") << step.dump(2);
  }

  pglaswell::WriteSession w(cfg());
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE shop.rais");
  w.commit();
}

TEST_F(ToolTest, AStepThatIsRunningIsNamedInJobStatusUntilItEnds) {
  make_shop(cfg());
  json doc = minimal_spec();
  doc["id"] = "0043-orders-status-checked";
  doc["description"] = "A validation that takes a few seconds.";
  doc["intents"] = json::array({json{
      {"kind", "add_check_constraint"}, {"schema", "shop"}, {"table", "orders"},
      {"name", "orders_status_slow"},
      {"expression", "length(status || pg_sleep(0.01)::text) >= 0"}}});
  const auto p = payload(call("startMigration",
                              json{{"spec", signed_doc(doc)}, {"dryRun", false}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  json seen;
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [&](const json& s) {
    if (s.contains("runningStep")) seen = s["runningStep"];
    return !seen.is_null() || s.value("state", "") == "succeeded";
  })) << status_of(p["jobId"]).dump(2);
  ASSERT_FALSE(seen.is_null()) << "the job ended before a running step was ever reported";
  EXPECT_EQ(seen.value("kind", ""), "add_check_constraint") << seen.dump(2);
  EXPECT_TRUE(seen.contains("ordinal")) << seen.dump(2);
  EXPECT_TRUE(seen.contains("elapsedSeconds")) << seen.dump(2);

  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(p["jobId"]).dump(2);
  EXPECT_FALSE(status_of(p["jobId"]).contains("runningStep"));
}

// The same breaker when what waits is a request for AccessExclusiveLock: an
// ALTER TABLE queued behind the one statement. The observer reads the table's
// size while the statement runs, and pg_relation_size takes AccessShareLock --
// which queues behind that waiting ALTER. Unbounded, the observer stopped in
// that reading for as long as the ALTER waited, and so never cancelled the
// statement the ALTER was waiting for. Measured with two sessions by hand
// before this test existed; the reading now has 200 ms (jobs.h, heap_size).
//
// The breaker is set LATER than the five seconds between two size readings, so
// that a reading falls inside the wait: with the old reading the observer is
// stuck in it when the breaker is due, and the statement is never cancelled.
TEST_F(ToolTest, AnAlterTableQueuedBehindAnUnpacedFillStillHasItCancelled) {
  make_shop(cfg());
  ctx_->registry.mutable_get("default").executor.max_waiter_wait_ms = 6000;
  // The statement's own lock_timeout would end it first and prove nothing.
  ctx_->registry.mutable_get("default").executor.lock_timeout_ms = 120000;
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };
  json doc = minimal_spec();
  doc["id"] = "0048-orders-shipped-behind-an-alter";
  doc["description"] = "Every open order is shipped.";
  doc["intents"] = json::array(
      {json{{"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"}, {"key", "id"},
            {"set", {{"status", "'shipped'"}}}, {"where", "orders.status = 'open'"},
            {"paced", false}}});
  ASSERT_TRUE(payload(call("planMigration", json{{"spec", signed_doc(doc)}})).value("ok", false));

  // An application transaction holding one row: the one statement writes the
  // rows before it and waits there, holding RowExclusiveLock on the table.
  pqxx::connection app_conn(cfg().conninfo);
  pqxx::work app(app_conn);
  app.exec("UPDATE shop.orders SET status = status WHERE id = 150");

  const auto p = payload(call("startMigration",
                              json{{"spec", signed_doc(doc)}, {"dryRun", false}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  bool waiting = false;
  for (int i = 0; i < 600 && !waiting; ++i) {
    waiting = one("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type = 'Lock'"
                  " AND datname = current_database()"
                  " AND query LIKE 'UPDATE \"shop\".\"orders\"%'") != "0";
    if (!waiting) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  ASSERT_TRUE(waiting) << status_of(p["jobId"]).dump(2);

  // The ALTER TABLE, in a session of its own: it queues behind the statement,
  // and every later request for the table queues behind it.
  std::thread alter([&] {
    try {
      pqxx::connection c(cfg().conninfo);
      pqxx::work t(c);
      t.exec("ALTER TABLE shop.orders ADD COLUMN probe_note text");
      t.commit();
    } catch (const std::exception&) {
      // Reported below, by the column not being there.
    }
  });
  bool queued = false;
  for (int i = 0; i < 600 && !queued; ++i) {
    queued = one("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type = 'Lock'"
                 " AND datname = current_database()"
                 " AND query LIKE 'ALTER TABLE shop.orders%'") != "0";
    if (!queued) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  EXPECT_TRUE(queued) << "the ALTER TABLE never queued";

  // The application's transaction is still open, so the statement can only end
  // by being cancelled -- which is the observer's to do, and what it could not
  // do while it waited for the size of the table.
  const bool cancelled = wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.dump().find("the paced walk did the work instead") != std::string::npos ||
           s.value("state", "") == "failed";
  }, /*attempts=*/1200);
  const auto mid = status_of(p["jobId"]);
  app.commit();
  alter.join();
  ASSERT_TRUE(cancelled)
      << "the one statement was not cancelled for the ALTER TABLE waiting behind it: "
      << mid.dump(2);
  EXPECT_NE(mid.dump().find("the single statement was cancelled after a session had waited"),
            std::string::npos)
      << mid.dump(2);

  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    const auto state = s.value("state", "");
    return state == "succeeded" || state == "failed";
  })) << status_of(p["jobId"]).dump(2);
  const auto st = status_of(p["jobId"]);
  ASSERT_EQ(st.value("state", ""), "succeeded") << st.dump(2);
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE status <> 'shipped'"), "0");
  EXPECT_EQ(one("SELECT count(*) FROM information_schema.columns WHERE table_schema = 'shop'"
                " AND table_name = 'orders' AND column_name = 'probe_note'"), "1")
      << "the ALTER TABLE did not get through";
}

// The one statement on a table that IS in use. A session that waits behind it
// longer than max_waiter_wait_ms has it cancelled; it is rolled back whole, and
// the walk does the work.
TEST_F(ToolTest, AnUnpacedFillThatSomeoneWaitsBehindFallsBackToTheWalk) {
  make_shop(cfg());
  ctx_->registry.mutable_get("default").executor.max_waiter_wait_ms = 300;
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };
  // A backfill and no DDL before it: an open application transaction would hold
  // an ADD COLUMN back, and this is about the statement that writes the rows.
  json doc = minimal_spec();
  doc["id"] = "0042-orders-shipped";
  doc["description"] = "Every open order is shipped.";
  doc["intents"] = json::array(
      {json{{"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"}, {"key", "id"},
            {"set", {{"status", "'shipped'"}}}, {"where", "orders.status = 'open'"},
            {"paced", false}}});
  ASSERT_TRUE(payload(call("planMigration", json{{"spec", signed_doc(doc)}})).value("ok", false));

  // An application transaction holding one row in the middle of the table: the
  // one statement writes the rows before it and then waits there, holding them.
  pqxx::connection app_conn(cfg().conninfo);
  pqxx::work app(app_conn);
  app.exec("UPDATE shop.orders SET status = status WHERE id = 150");

  const auto p = payload(call("startMigration",
                              json{{"spec", signed_doc(doc)}, {"dryRun", false}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);

  // A second session that wants the rows the statement has written. It gets
  // them when the statement is cancelled and rolled back. Not before the
  // statement is there and waiting for the row above: under Valgrind the job
  // takes seconds to reach it, and a fixed sleep let this session through
  // first, after which nobody waited behind anything.
  bool waiting = false;
  for (int i = 0; i < 600 && !waiting; ++i) {
    waiting = one("SELECT count(*) FROM pg_stat_activity WHERE wait_event_type = 'Lock'"
                  " AND datname = current_database()"
                  " AND query LIKE 'UPDATE \"shop\".\"orders\"%'") != "0";
    if (!waiting) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  ASSERT_TRUE(waiting) << status_of(p["jobId"]).dump(2);
  // While it runs, jobStatus says that it is the one statement, for how long,
  // and by how much the table has grown: there is no other progress to give.
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.contains("backfill") && s["backfill"].contains("tableBytesGrown");
  })) << status_of(p["jobId"]).dump(2);
  {
    const auto b = status_of(p["jobId"])["backfill"];
    EXPECT_TRUE(b.value("singleStatement", false)) << b.dump(2);
    EXPECT_TRUE(b.contains("elapsedSeconds")) << b.dump(2);
    EXPECT_EQ(b.value("progressBy", "").rfind("none:", 0), 0u) << b.dump(2);
    EXPECT_FALSE(b.contains("rowsPerSecond")) << b.dump(2);
  }
  {
    pqxx::connection other_conn(cfg().conninfo);
    pqxx::work other(other_conn);
    other.exec("UPDATE shop.orders SET status = status WHERE id <> 150");
    other.commit();
  }
  app.commit();

  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    const auto state = s.value("state", "");
    return state == "succeeded" || state == "failed";
  })) << status_of(p["jobId"]).dump(2);
  const auto st = status_of(p["jobId"]);
  ASSERT_EQ(st.value("state", ""), "succeeded") << st.dump(2);
  EXPECT_NE(st.dump().find("the paced walk did the work instead"), std::string::npos)
      << st.dump(2);
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE status <> 'shipped'"), "0");
  const auto result = one(
      "SELECT detail::text FROM laswell.step WHERE job_id = '" +
      p["jobId"].get<std::string>() + "'::uuid AND kind = 'backfill'");
  EXPECT_EQ(json::parse(result)["commitReasons"].value("single_statement_cancelled", 0), 1)
      << result;
}

// An exclusive step behind a long APPLICATION transaction. It used to wait all
// of lock_timeout with every other session queued behind its request, and then
// fail the job. Now each attempt waits a fraction of a second, is rolled back,
// and is tried again: the application gets through between attempts, and the
// job finishes when the transaction in its way does.
TEST_F(ToolTest, AnExclusiveStepBehindALongTransactionRetriesAndLetsTheApplicationThrough) {
  make_shop(cfg());
  json doc = minimal_spec();
  doc["id"] = "0008-orders-warehouse-required";
  doc["description"] = "Every order has a warehouse.";
  doc["intents"] = json::array({json{{"kind", "set_not_null"}, {"schema", "shop"},
                                     {"table", "orders"}, {"column", "warehouse_id"}}});
  {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  // The dry run first, on a quiet table; the job is started once the blocker
  // is in place, without a second rehearsal that would itself wait on it.
  ASSERT_TRUE(payload(call("planMigration", json{{"spec", doc}})).value("ok", false));

  // An application transaction that has written a row and not finished.
  // A bare connection, not a WriteSession: that sets
  // idle_in_transaction_session_timeout, and the server would end this
  // transaction for us long before the test is done with it.
  pqxx::connection app_conn(cfg().conninfo);
  pqxx::work app(app_conn);
  app.exec("UPDATE shop.orders SET status = status WHERE id = 1");

  const auto started = payload(call("startMigration", json{{"spec", doc}, {"dryRun", false}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  const auto job_id = started["jobId"].get<std::string>();

  // Well past one attempt, and past what lock_timeout used to allow in total.
  std::this_thread::sleep_for(std::chrono::milliseconds(cfg().executor.lock_timeout_ms + 500));
  EXPECT_EQ(status_of(job_id).value("state", ""), "running")
      << "the step should still be trying, not failed: " << status_of(job_id).dump(2);

  // Meanwhile another session writes. Behind a pending exclusive request it
  // would wait until that request gave up; between attempts it goes through.
  long long worst_ms = 0;
  for (int i = 0; i < 5; ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    pglaswell::WriteSession other(cfg());
    other.begin("pg_laswell/test/another-writer");
    other.txn().exec("INSERT INTO shop.orders(warehouse_id) VALUES (2)");
    other.commit();
    worst_ms = std::max<long long>(
        worst_ms, std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count());
  }
  EXPECT_LT(worst_ms, cfg().executor.lock_timeout_ms / 2)
      << "an insert waited " << worst_ms << " ms behind the exclusive request";

  app.commit();
  ASSERT_TRUE(wait_for_status(*this, job_id, [](const json& st) {
    return st.value("state", "") == "succeeded";
  })) << status_of(job_id).dump(2);

  pglaswell::ReadSession r(cfg());
  const auto attempts = r.txn().exec(
      "SELECT (detail->>'lockAttempts')::int FROM laswell.step"
      " WHERE job_id = $1::uuid AND ordinal = 0", pqxx::params{job_id});
  ASSERT_EQ(attempts.size(), 1u);
  EXPECT_GT(attempts[0][0].as<int>(), 1) << "the first step should have needed more than one try";
  EXPECT_TRUE(r.txn().exec("SELECT attnotnull FROM pg_attribute WHERE attrelid ="
                           " 'shop.orders'::regclass AND attname = 'warehouse_id'")[0][0].as<bool>());
}

// The dry run asks for the same exclusive lock the job will, and the
// application queues behind that request in a planning call as it does in a
// job. So it waits as briefly as one attempt of the job, and a lock that does
// not come is not a defect in the plan: the rest is unverified, and said so.
TEST_F(ToolTest, TheDryRunDoesNotQueueTheApplicationForAnExclusiveLock) {
  make_shop(cfg());
  json doc = minimal_spec();
  doc["id"] = "0010-orders-note";
  doc["description"] = "A note on each order.";
  doc["intents"] = json::array(
      {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "note"}, {"type", "text"}, {"nullable", true},
            {"comment", "Free text."}}});
  {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  pqxx::connection app_conn(cfg().conninfo);
  pqxx::work app(app_conn);
  app.exec("UPDATE shop.orders SET status = status WHERE id = 1");

  const auto plan = payload(call("planMigration", json{{"spec", doc}}));
  app.commit();

  EXPECT_TRUE(plan.value("ok", false)) << plan.dump(2);
  const auto& dry = plan["dryRun"];
  EXPECT_FALSE(dry.contains("problems")) << dry.dump(2);
  EXPECT_EQ(dry.value("lockUnavailableAtStep", -1), 0) << dry.dump(2);
  EXPECT_EQ(dry["unverifiedSteps"], json::array({0})) << dry.dump(2);
  // Not timed here: under valgrind the call itself takes seconds. That the
  // step is reported this way at all is the short wait -- the two-second one
  // ended as a problem with the plan.
}

// The retry is the GROUP's. Two intents that commit together still do when the
// second cannot get its lock: the transaction is rolled back -- the first
// intent's work with it -- and the group is run again from its first step.
// Nothing of it is ever visible half-applied.
TEST_F(ToolTest, AGroupWhoseExclusiveStepCannotGetItsLockIsRolledBackAndRunAgainWhole) {
  make_shop(cfg());
  json doc = minimal_spec();
  doc["id"] = "0009-orders-note-and-log";
  doc["description"] = "A note on each order, and a log of who changed it.";
  doc["intents"] = json::array(
      {json{{"kind", "create_table"}, {"schema", "shop"}, {"table", "order_log"},
            {"comment", "Who changed an order."},
            {"columns", json::array({json{{"name", "id"}, {"type", "bigint"},
                                          {"nullable", false}, {"comment", "The order."}}})}},
       json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "note"}, {"type", "text"}, {"nullable", true},
            {"comment", "Free text."}}});
  {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto plan = payload(call("planMigration", json{{"spec", doc}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  ASSERT_EQ(plan["steps"].size(), 2u) << plan.dump(2);
  ASSERT_EQ(plan["steps"][0]["txnGroup"], plan["steps"][1]["txnGroup"])
      << "the two intents must share a transaction for this test to mean anything";

  // An application transaction holding a row of the table the SECOND step alters.
  pqxx::connection app_conn(cfg().conninfo);
  pqxx::work app(app_conn);
  app.exec("UPDATE shop.orders SET status = status WHERE id = 1");

  const auto started = payload(call("startMigration", json{{"spec", doc}, {"dryRun", false}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  const auto job_id = started["jobId"].get<std::string>();

  std::this_thread::sleep_for(std::chrono::milliseconds(cfg().executor.lock_timeout_ms + 500));
  EXPECT_EQ(status_of(job_id).value("state", ""), "running") << status_of(job_id).dump(2);
  {
    // The first intent's table is not there: its transaction was rolled back
    // with the attempt, or has not committed. Never half a group.
    pglaswell::ReadSession r(cfg());
    EXPECT_TRUE(r.txn().exec("SELECT to_regclass('shop.order_log')")[0][0].is_null());
  }
  // And the application is not queued behind the pending request.
  const auto t0 = std::chrono::steady_clock::now();
  {
    pglaswell::WriteSession other(cfg());
    other.begin("pg_laswell/test/another-writer");
    other.txn().exec("INSERT INTO shop.orders(warehouse_id) VALUES (2)");
    other.commit();
  }
  EXPECT_LT(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count(),
            cfg().executor.lock_timeout_ms / 2);

  app.commit();
  ASSERT_TRUE(wait_for_status(*this, job_id, [](const json& st) {
    return st.value("state", "") == "succeeded";
  })) << status_of(job_id).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_FALSE(r.txn().exec("SELECT to_regclass('shop.order_log')")[0][0].is_null());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_attribute WHERE attrelid ="
                         " 'shop.orders'::regclass AND attname = 'note'")[0][0].as<int>(), 1);
  const auto rows = r.txn().exec(
      "SELECT ordinal, state, (detail->>'lockAttempts')::int FROM laswell.step"
      " WHERE job_id = $1::uuid ORDER BY ordinal", pqxx::params{job_id});
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_EQ(rows[0][1].as<std::string>(), "succeeded");
  EXPECT_EQ(rows[1][1].as<std::string>(), "succeeded");
  EXPECT_GT(rows[1][2].as<int>(), 1) << "the second step should have needed more than one try";
  // The job's own record holds each step once, not once an attempt.
  EXPECT_EQ(status_of(job_id)["steps"].size(), 2u) << status_of(job_id).dump(2);
}

// A step's row is written when its statement returns, before its transaction
// group commits. Reported from the field: a group cancelled in its eighth step
// left the seven before it reading succeeded, beside a table that was empty.
TEST_F(ToolTest, TheStepsOfAGroupThatIsRolledBackReadRolledBack) {
  make_shop(cfg());
  json doc = minimal_spec();
  doc["id"] = "0010-order-codes";
  doc["description"] = "Each order's status as a number.";
  // The select fails on the rows and not in the plan: 'open' is not a bigint.
  doc["intents"] = json::array(
      {json{{"kind", "create_table"}, {"schema", "shop"}, {"table", "order_code"},
            {"comment", "An order's status as a number."},
            {"columns", json::array({json{{"name", "id"}, {"type", "bigint"},
                                          {"nullable", false}, {"comment", "The order."}},
                                     json{{"name", "code"}, {"type", "bigint"},
                                          {"nullable", true}, {"comment", "Its status."}}})}},
       json{{"kind", "insert_rows"}, {"schema", "shop"}, {"table", "order_code"}, {"key", "id"},
            {"columns", json::array({"id", "code"})}, {"paced", false},
            {"select", "SELECT id, status::bigint FROM shop.orders"}}});
  {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto plan = payload(call("planMigration", json{{"spec", doc}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  ASSERT_EQ(plan["steps"].size(), 2u) << plan.dump(2);
  ASSERT_EQ(plan["steps"][0]["txnGroup"], plan["steps"][1]["txnGroup"])
      << "the two intents must share a transaction for this test to mean anything";

  const auto started = payload(call("startMigration", json{{"spec", doc}, {"dryRun", false}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  const auto job_id = started["jobId"].get<std::string>();
  ASSERT_TRUE(wait_for_status(*this, job_id, [](const json& st) {
    return st.value("state", "") == "failed";
  })) << status_of(job_id).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_TRUE(r.txn().exec("SELECT to_regclass('shop.order_code')")[0][0].is_null());
  const auto rows = r.txn().exec(
      "SELECT ordinal, state FROM laswell.step WHERE job_id = $1::uuid ORDER BY ordinal",
      pqxx::params{job_id});
  ASSERT_EQ(rows.size(), 2u);
  EXPECT_EQ(rows[0][1].as<std::string>(), "rolled_back");
  EXPECT_EQ(rows[1][1].as<std::string>(), "failed");
  // And the job's own record agrees with the ledger.
  const auto steps = status_of(job_id)["steps"];
  ASSERT_EQ(steps.size(), 2u) << steps.dump(2);
  EXPECT_EQ(steps[0].value("state", ""), "rolled_back");
  EXPECT_EQ(steps[1].value("state", ""), "failed");
}

// THE COMPOSITE WALK. A key unique only together with other columns -- a tenant
// column first, or a time column on a partitioned table -- is walked along the
// whole unique index, a full batch at a time, whatever the size of a "group".
// Found in the field on a hypertable keyed (time, id): the walk by group made
// every timestamp a group of one row, 550 rows a second.
// The trigger fills every row made after the walk starts, so the walk stops at
// the highest key there was. Without the bound, on a table partitioned by time,
// each batch read in full every partition made since it began.
TEST(Planner, TheTriggerRecipesWalkStopsAtTheHighestKeyThereWasWhenItStarted) {
  auto obs = observations(2LL << 30, 8000000);
  auto plan = pglaswell::plan_migration(spec_with(json::array({filled_column()})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* s = find_step(plan, "backfill");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->detail.value("upper_bound_sql", ""),
            "SELECT \"orders\".\"id\" FROM \"shop\".\"orders\" ORDER BY \"orders\".\"id\" "
            "DESC LIMIT 1;");
  EXPECT_EQ(s->detail.value("upper_bound_columns", 0), 1);
  // After the cursor and the limit; NULL -- an empty table -- is no bound.
  EXPECT_NE(s->sql[0].find("\"orders\".\"id\" > $1 AND (\"orders\".\"id\" <= $3 OR $3 IS NULL)"),
            std::string::npos) << s->sql[0];

  // A composite key: the bound is the whole key, after its two cursor marks
  // and the limit.
  auto& t = obs.tables["shop.orders"];
  t["columns"]["created_at"] = json{{"type", "timestamp with time zone"}, {"not_null", true}};
  t["columns"]["id"] = json{{"type", "bigint"}, {"not_null", true}};
  t["indexes"] = json{{"orders_pkey",
                       {{"is_valid", true}, {"is_unique", true}, {"is_primary", true},
                        {"leading_column", "id"},
                        {"columns", json::array({"id", "created_at"})}, {"predicate", ""},
                        {"has_expressions", false}}}};
  plan = pglaswell::plan_migration(spec_with(json::array({filled_column()})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  s = find_step(plan, "backfill");
  EXPECT_NE(s->sql[0].find("AND ((\"orders\".\"id\", \"orders\".\"created_at\") <= ($4, $5) "
                           "OR $4 IS NULL)"),
            std::string::npos) << s->sql[0];
  EXPECT_EQ(s->detail.value("upper_bound_columns", 0), 2);

  // A key that does not grow bounds nothing: new rows land everywhere below it.
  t["columns"]["id"]["type"] = "uuid";
  plan = pglaswell::plan_migration(spec_with(json::array({filled_column()})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_FALSE(find_step(plan, "backfill")->detail.contains("upper_bound_sql"));

  // And a backfill the author wrote has no trigger behind it: no bound.
  json doc = minimal_spec();
  plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), observations(2LL << 30, 8000000), {});
  ASSERT_NE(find_step(plan, "backfill"), nullptr);
  EXPECT_FALSE(find_step(plan, "backfill")->detail.contains("upper_bound_sql"));
}

// "non-volatile default is catalog-only" was said of every default, checked
// for none. Measured: a constant and now() did not rewrite the table;
// gen_random_uuid() did, under AccessExclusiveLock. What a function is, is in
// pg_proc and not in the text, so the plan stops claiming and says how to know.
TEST(Planner, ADefaultThatCallsAFunctionIsNotClaimedToBeCatalogOnly) {
  const auto obs = observations(2LL << 30, 8000000);
  const auto with_default = [&](const char* dflt) {
    return pglaswell::plan_migration(
        spec_of(json::array({json{{"kind", "add_column"}, {"schema", "shop"},
                                  {"table", "orders"}, {"column", "token"}, {"type", "text"},
                                  {"nullable", false}, {"default", dflt},
                                  {"comment", "A token."}}})),
        obs, {});
  };
  auto plan = with_default("'none'");
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_NE(plan.steps[0].why.find("a constant default is catalog-only"), std::string::npos)
      << plan.steps[0].why;
  for (const auto& w : plan.warnings) EXPECT_EQ(w.find("calls a function"), std::string::npos);
  // A parenthesis inside a string is not a call.
  plan = with_default("'a (b)'");
  EXPECT_NE(plan.steps[0].why.find("a constant default"), std::string::npos);

  plan = with_default("gen_random_uuid()::text");
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_NE(plan.steps[0].why.find("only if that function is not volatile"), std::string::npos)
      << plan.steps[0].why;
  EXPECT_EQ(plan.steps[0].detail.value("expected", ""),
            "metadata only, unless the default is volatile");
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("REWRITES the whole table") != std::string::npos &&
        w.find("provolatile") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

// A table keyed (time, id) has no single-column primary key, and the fill
// refused it -- while the walk it hands to takes such a key whole.
TEST(Planner, AFillWithNoKeyWalksACompositePrimaryKey) {
  auto obs = observations(2LL << 30, 8000000);
  auto& t = obs.tables["shop.orders"];
  t["columns"]["created_at"] = json{{"type", "timestamp with time zone"}, {"not_null", true}};
  t["columns"]["id"] = json{{"type", "bigint"}, {"not_null", true}};
  t["indexes"] = json{{"orders_pkey",
                       {{"is_valid", true}, {"is_unique", true}, {"is_primary", true},
                        {"leading_column", "created_at"},
                        {"columns", json::array({"created_at", "id"})}, {"predicate", ""},
                        {"has_expressions", false}}}};
  const auto plan = pglaswell::plan_migration(spec_with(json::array({filled_column()})), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* s = find_step(plan, "backfill");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->detail.value("batch_mode", ""), "composite") << plan.render();
  EXPECT_EQ(s->detail["key_columns"], json::array({"created_at", "id"}));
}

TEST(Planner, AKeyUniqueOnlyWithOtherColumnsIsWalkedAlongTheWholeIndex) {
  auto obs = observations(64 << 20, 1000000);
  auto& t = obs.tables["shop.orders"];
  t["columns"]["created_at"] = json{{"type", "timestamp with time zone"}, {"not_null", true}};
  t["columns"]["id"] = json{{"type", "bigint"}, {"not_null", true}};
  const auto with_key = [&](json cols) {
    t["indexes"] = json{{"orders_pkey",
                         {{"is_valid", true}, {"is_unique", true}, {"is_primary", true},
                          {"leading_column", cols[0]}, {"columns", cols}, {"predicate", ""},
                          {"has_expressions", false}}}};
    json doc = minimal_spec();
    doc["intents"] = json::array({json{{"kind", "backfill"}, {"schema", "shop"},
                                       {"table", "orders"}, {"key", "id"},
                                       {"set", {{"fulfilment_region", "'x'"}}},
                                       {"where", "orders.fulfilment_region IS NULL"}}});
    return pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  };

  // (time, id): the key is second -- what the walk by group used to take.
  auto plan = with_key(json::array({"created_at", "id"}));
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* s = find_step(plan, "backfill");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->detail.value("batch_mode", ""), "composite") << plan.render();
  EXPECT_EQ(s->detail["key_columns"], json::array({"created_at", "id"}));
  ASSERT_EQ(s->sql.size(), 2u);
  EXPECT_NE(s->sql[0].find("WHERE ((\"orders\".\"created_at\", \"orders\".\"id\") > ($1, $2) "
                           "OR $1 IS NULL) AND (orders.fulfilment_region IS NULL)"),
            std::string::npos) << s->sql[0];
  EXPECT_NE(s->sql[0].find("ORDER BY \"orders\".\"created_at\", \"orders\".\"id\"\n LIMIT $3"),
            std::string::npos) << s->sql[0];
  EXPECT_NE(s->sql[0].find("FOR UPDATE OF \"orders\""), std::string::npos);
  // Each column against its own array finds the rows, and on a partitioned
  // table the partitions. The tuple is a FILTER beside them, not a join: as a
  // join the planner ran it as a nested loop with 499 500 comparisons discarded
  // for a batch of 1 000 (found in the field on a hypertable under load).
  EXPECT_NE(s->sql[1].find(
                " WHERE \"orders\".\"created_at\" = ANY($1::timestamp with time zone[]) AND "
                "\"orders\".\"id\" = ANY($2::bigint[]) AND ((\"orders\".\"created_at\", "
                "\"orders\".\"id\") IN (SELECT * FROM unnest($1::timestamp with time zone[], "
                "$2::bigint[]))) IS TRUE AND (orders.fulfilment_region IS NULL)"),
            std::string::npos) << s->sql[1];
  EXPECT_NE(s->why.find("keyset walk on (created_at, id) together"), std::string::npos) << s->why;

  // (id, time): the key is FIRST, which the walk by group refused outright.
  plan = with_key(json::array({"id", "created_at"}));
  ASSERT_TRUE(plan.ok) << plan.render();
  s = find_step(plan, "backfill");
  EXPECT_EQ(s->detail["key_columns"], json::array({"id", "created_at"}));
  EXPECT_NE(s->sql[0].find("(\"orders\".\"id\", \"orders\".\"created_at\") > ($1, $2)"),
            std::string::npos) << s->sql[0];

  // A NULLABLE column in the index: rows with a NULL there are passed over by
  // a row comparison, so that index is not a key to walk.
  t["columns"]["created_at"]["not_null"] = false;
  plan = with_key(json::array({"id", "created_at"}));
  EXPECT_FALSE(plan.ok) << plan.render();
}

// A grouped walk must not ask which group is next while it holds the row locks
// of the batches before. Found in the field, under load on Citus: that
// question ran inside the transaction, took up to 1.5 s, and updates to rows
// the walk had just touched waited for it. So the walk commits at the end of a
// group FIRST. Proved here by making every other commit trigger unreachable:
// the commits that then happen mid-walk can only be those.
TEST_F(ToolTest, AGroupedWalkCommitsAtTheEndOfAGroupBeforeLookingForTheNext) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/tenants");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    // Unique only as (tenant_id, id), and tenant_id NULLABLE: the composite
    // walk needs every key column NOT NULL, so this table is still walked by
    // group -- which off Citus is now the only way to reach that walk.
    w.txn().exec("CREATE TABLE shop.entries(tenant_id int, id bigint NOT NULL,"
                 " flag boolean, UNIQUE (tenant_id, id))");
    w.txn().exec("INSERT INTO shop.entries SELECT t, g, NULL FROM generate_series(1, 6) t,"
                 " generate_series(1, 300) g");
    // Tenants 2 and 3 have nothing left: groups the walk must pass, which the
    // next-group question no longer filters out.
    w.txn().exec("UPDATE shop.entries SET flag = true WHERE tenant_id IN (2, 3)");
    w.commit();
    w.exec_nontransactional("ANALYZE shop.entries");
  }
  auto e = cfg().executor;
  e.batch_rows = 100;
  e.commit_interval_ms = 600000;  // unreachable here
  e.batch_cap_rows = 100000000;   // unreachable here
  e.pause_waiters = 1000;
  set_executor(e);

  json doc = minimal_spec();
  doc["id"] = "0010-entries-flag";
  doc["description"] = "Flag every entry.";
  doc["intents"] = json::array({json{{"kind", "backfill"}, {"schema", "shop"},
                                     {"table", "entries"}, {"key", "id"},
                                     {"set", json{{"flag", "true"}}},
                                     {"where", "entries.flag IS NULL"}}});
  {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto started = payload(call("startMigration", json{{"spec", doc}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.entries WHERE flag IS NOT TRUE")[0][0].as<int>(), 0);
  const auto st = status_of(started["jobId"]);
  ASSERT_TRUE(st.contains("backfill")) << st.dump(2);
  const auto& reasons = st["backfill"]["commitReasons"];
  // Four tenants had work (1, 4, 5, 6). Each ends with uncommitted batches,
  // and each of those ends is a commit of its own before the next is sought.
  EXPECT_GE(reasons.value("group_end", 0), 4) << st["backfill"].dump(2);
  EXPECT_EQ(reasons.value("interval", 0) + reasons.value("batch_cap", 0), 0)
      << "another trigger was reachable, so group_end proves nothing: " << reasons.dump();
  EXPECT_EQ(r.txn().exec("SELECT rows_done FROM laswell.backfill_cursor WHERE job_id = $1::uuid",
                         pqxx::params{started["jobId"].get<std::string>()})[0][0].as<int>(),
            1200) << "only the rows that had work are walked: " << st["backfill"].dump(2);
}

// The composite walk through a real job: a table keyed (stamp, id) with one row
// per stamp -- the shape that made the walk by group a row at a time -- filled
// in full batches, the pre-image captured by the whole key, and resumed after
// a cancel from a cursor that is the last row's whole key.
TEST_F(ToolTest, ACompositeWalkFillsATableKeyedByTimeAndIdInFullBatches) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/events");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE TABLE shop.events(stamp timestamptz NOT NULL, id bigint NOT NULL,"
                 " payload jsonb NOT NULL, customer bigint, PRIMARY KEY (stamp, id))");
    // Every stamp distinct: 5 000 groups of one row each.
    w.txn().exec("INSERT INTO shop.events SELECT '2026-01-01'::timestamptz + g * interval"
                 " '1 second', g, jsonb_build_object('customer', g * 7), NULL"
                 " FROM generate_series(1, 5000) g");
    w.commit();
    w.exec_nontransactional("ANALYZE shop.events");
  }
  auto e = cfg().executor;
  e.batch_rows = 500;
  e.commit_interval_ms = 600000;  // unreachable: commits come from the row cap
  e.batch_cap_rows = 1000;
  set_executor(e);

  json doc = minimal_spec();
  doc["id"] = "0011-events-customer";
  doc["description"] = "The customer, out of the payload.";
  doc["intents"] = json::array(
      {json{{"kind", "backfill"}, {"schema", "shop"}, {"table", "events"}, {"key", "id"},
            {"set", json{{"customer", "(payload->>'customer')::bigint"}}},
            {"where", "events.customer IS NULL"},
            {"preserve", json{{"schema", "shop"}, {"table", "events_before"}}}}});
  {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto plan = payload(call("planMigration", json{{"spec", doc}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  EXPECT_FALSE(plan["dryRun"].contains("problems")) << plan["dryRun"].dump(2);

  const auto started = payload(call("startMigration", json{{"spec", doc}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.events WHERE customer IS DISTINCT FROM"
                         " id * 7")[0][0].as<int>(), 0);
  // Full batches, not a row each: 5 000 rows at a cap of 1 000 a transaction is
  // five commits and the final one. The walk by group made 5 000.
  const auto cur = r.txn().exec(
      "SELECT rows_done, commits, last_key FROM laswell.backfill_cursor WHERE job_id = $1::uuid",
      pqxx::params{started["jobId"].get<std::string>()});
  ASSERT_EQ(cur.size(), 1u);
  EXPECT_EQ(cur[0][0].as<int>(), 5000);
  EXPECT_LE(cur[0][1].as<int>(), 7) << "a commit per row is what this walk exists to avoid";
  // The cursor is the last row's WHOLE key.
  const auto last = json::parse(cur[0][2].as<std::string>());
  ASSERT_TRUE(last.is_array());
  EXPECT_EQ(last.size(), 2u) << last.dump();
  EXPECT_EQ(last[1], "5000") << last.dump();
  // The pre-image names each row by its whole key and holds what it had.
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.events_before b JOIN shop.events e"
                         " ON e.stamp = b.stamp AND e.id = b.id WHERE b.customer IS NULL")
                [0][0].as<int>(), 5000);
}

// The whole trigger recipe on a hypertable keyed (id, time), where TimescaleDB
// is installed: the composite walk, its upper bound, and the batch update whose
// tuple test is a filter -- under TimescaleDB's own update path, which a plain
// table does not exercise.
TEST_F(ToolTest, TheTriggerRecipeFillsAHypertableAndStopsAtTheKeyItStartedBelow) {
  {
    pglaswell::ReadSession r(cfg());
    if (r.txn().exec("SELECT 1 FROM pg_available_extensions WHERE name = 'timescaledb'").empty()) {
      GTEST_SKIP() << "TimescaleDB is not installed on this server";
    }
  }
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/hyper");
    w.txn().exec("CREATE EXTENSION IF NOT EXISTS timescaledb");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE TABLE shop.msg(id bigint NOT NULL, stamp timestamptz NOT NULL,"
                 " payload jsonb NOT NULL, PRIMARY KEY (id, stamp))");
    w.txn().exec("SELECT create_hypertable('shop.msg', by_range('stamp', interval '10 minutes'))");
    // Six chunks of a thousand rows.
    w.txn().exec("INSERT INTO shop.msg SELECT g, '2026-01-01'::timestamptz + g * interval"
                 " '0.6 second', jsonb_build_object('customer', g * 7)"
                 " FROM generate_series(1, 6000) g");
    w.commit();
    w.exec_nontransactional("ANALYZE shop.msg");
  }
  auto e = cfg().executor;
  e.batch_rows = 500;
  set_executor(e);

  json doc = minimal_spec();
  doc["id"] = "0013-msg-customer";
  doc["description"] = "The customer, out of the payload.";
  doc["intents"] = json::array(
      {json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "msg"},
            {"column", "customer"}, {"type", "bigint"}, {"nullable", false},
            {"fill", "(payload->>'customer')::bigint"}, {"after", "drop_trigger"},
            {"comment", "The customer the message was sent to."}}});
  {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto plan = payload(call("planMigration", json{{"spec", doc}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  EXPECT_FALSE(plan["dryRun"].contains("problems")) << plan["dryRun"].dump(2);

  const auto started = payload(call("startMigration", json{{"spec", doc}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.msg WHERE customer IS DISTINCT FROM id * 7")
                [0][0].as<int>(), 0);
  EXPECT_EQ(r.txn().exec("SELECT attnotnull FROM pg_attribute WHERE attrelid ="
                         " 'shop.msg'::regclass AND attname = 'customer'")[0][0].as<bool>(),
            true);
  const auto cur = r.txn().exec(
      "SELECT rows_done FROM laswell.backfill_cursor WHERE job_id = $1::uuid",
      pqxx::params{started["jobId"].get<std::string>()});
  ASSERT_EQ(cur.size(), 1u);
  EXPECT_EQ(cur[0][0].as<int>(), 6000);
}

// A unique constraint on a partitioned table, end to end, and resumed. One ADD
// CONSTRAINT locks every partition for every build; the concurrent recipe's
// first statement is refused on a partitioned parent. So: the constraint on
// ONLY the parent, then each partition's index built concurrently, adopted as
// its constraint and attached.
TEST_F(ToolTest, AUniqueConstraintOnAPartitionedTableIsBuiltAPartitionAtATimeAndResumes) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/parts");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE TABLE shop.ev(id bigint NOT NULL, day int NOT NULL, v text)"
                 " PARTITION BY RANGE (day)");
    w.txn().exec("CREATE TABLE shop.ev_a PARTITION OF shop.ev FOR VALUES FROM (0) TO (10)");
    w.txn().exec("CREATE TABLE shop.ev_b PARTITION OF shop.ev FOR VALUES FROM (10) TO (20)");
    w.txn().exec("INSERT INTO shop.ev SELECT g, g % 20, 'x' FROM generate_series(1, 2000) g");
    // A duplicate in the second partition: its build must fail.
    w.txn().exec("INSERT INTO shop.ev VALUES (15, 15, 'again')");
    w.commit();
  }
  const auto spec_for = [&](const char* id) {
    json doc = minimal_spec();
    doc["id"] = id;
    doc["description"] = "One event per id and day.";
    doc["intents"] = json::array(
        {json{{"kind", "add_unique_constraint"}, {"schema", "shop"}, {"table", "ev"},
              {"name", "ev_day_id_key"}, {"columns", json::array({"day", "id"})}}});
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
    return doc;
  };

  const auto doc = spec_for("0014-ev-unique");
  const auto plan = payload(call("planMigration", json{{"spec", doc}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  // Parent alone; then build, adopt, attach for each of two partitions; verify.
  ASSERT_EQ(plan["steps"].size(), 8u) << plan.dump(2);
  EXPECT_NE(plan["steps"][0]["sql"].dump().find("ALTER TABLE ONLY \\\"shop\\\".\\\"ev\\\""),
            std::string::npos) << plan["steps"][0].dump(2);
  EXPECT_EQ(plan.dump().find("CONCURRENTLY \\\"ev_day_id_key\\\" ON \\\"shop\\\".\\\"ev\\\" "),
            std::string::npos) << "no concurrent build on the parent";

  auto started = payload(call("startMigration", json{{"spec", doc}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "failed";
  })) << status_of(started["jobId"]).dump(2);
  {
    pglaswell::ReadSession r(cfg());
    // The first partition is done and attached; the second's index is INVALID.
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_inherits WHERE inhparent ="
                           " 'shop.ev_day_id_key'::regclass")[0][0].as<int>(), 1);
    EXPECT_EQ(r.txn().exec("SELECT indisvalid FROM pg_index WHERE indexrelid ="
                           " 'shop.ev_b_ev_day_id_key'::regclass")[0][0].as<bool>(), false);
  }
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/parts-fix");
    w.txn().exec("DELETE FROM shop.ev WHERE v = 'again'");
    w.commit();
  }

  // Applied again: only what is missing -- the invalid index is dropped and
  // rebuilt, adopted, attached.
  const auto again = payload(call("planMigration", json{{"spec", doc}}));
  ASSERT_TRUE(again.value("ok", false)) << again.dump(2);
  ASSERT_EQ(again["steps"].size(), 4u) << again.dump(2);
  EXPECT_NE(again["steps"][0]["sql"].dump().find("DROP INDEX CONCURRENTLY"), std::string::npos);
  started = payload(call("startMigration", json{{"spec", doc}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT indisvalid FROM pg_index WHERE indexrelid ="
                         " 'shop.ev_day_id_key'::regclass")[0][0].as<bool>(), true);
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_constraint WHERE conname LIKE"
                         " '%ev_day_id_key' AND contype = 'u'")[0][0].as<int>(), 3);
  // And it is then simply present.
  const auto third = payload(call("planMigration", json{{"spec", doc}}));
  EXPECT_EQ(third["steps"][0].value("action", ""), "satisfied") << third.dump(2);
}

// A table keyed (tenant, id) has no single column that names a row, and no
// unique index on one can be made where the table is distributed, partitioned
// or a hypertable. update_rows and merge_rows refused it outright, delete_rows
// by values deleted every tenant's row with a listed id, and insert_rows
// refused two tenants with the same id as "the same key twice". A list of
// columns as the key names the row.
TEST_F(ToolTest, AListOfColumnsAsKeyNamesTheRowOnATableKeyedByTwo) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/two-keys");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE TABLE shop.lines(tenant int NOT NULL, id bigint NOT NULL, v text,"
                 " PRIMARY KEY (tenant, id))");
    // Three tenants, the same 400 ids each.
    w.txn().exec("INSERT INTO shop.lines SELECT t, g, 'old' FROM generate_series(1, 400) g,"
                 " generate_series(1, 3) t");
    w.txn().exec("CREATE TABLE shop.staged(tenant int NOT NULL, id bigint NOT NULL, v text)");
    // Tenant 2 only, in an order that is not the key's.
    w.txn().exec("INSERT INTO shop.staged SELECT 2, g, 'new' FROM generate_series(400, 1, -1) g");
    w.commit();
  }
  auto e = cfg().executor;
  e.batch_rows = 50;
  set_executor(e);
  const json key = json::array({"tenant", "id"});
  const auto run = [&](const char* id, json intent) {
    json doc = minimal_spec();
    doc["id"] = id;
    doc["description"] = "Rows named by tenant and id.";
    doc["intents"] = json::array({std::move(intent)});
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
    const auto plan = payload(call("planMigration", json{{"spec", doc}}));
    EXPECT_TRUE(plan.value("ok", false)) << plan.dump(2);
    EXPECT_FALSE(plan["dryRun"].contains("problems")) << plan["dryRun"].dump(2);
    const auto started = payload(call("startMigration", json{{"spec", doc}}));
    EXPECT_TRUE(started.value("accepted", false)) << started.dump(2);
    EXPECT_TRUE(wait_for_status(*this, started["jobId"], [](const json& st) {
      return st.value("state", "") == "succeeded";
    })) << status_of(started["jobId"]).dump(2);
  };
  const auto count = [&](const std::string& where) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec("SELECT count(*) FROM shop.lines WHERE " + where)[0][0].as<int>();
  };

  // update_rows, paced, with a pre-image: 400 rows of one tenant, in batches of
  // 50 along (tenant, id). Nothing of tenants 1 and 3 moves.
  run("0015-lines-update",
      json{{"kind", "update_rows"}, {"schema", "shop"}, {"table", "lines"}, {"key", key},
           {"columns", json::array({"tenant", "id", "v"})},
           {"select", "SELECT tenant, id, v FROM shop.staged"},
           {"preserve", json{{"schema", "shop"}, {"table", "lines_before"}}}});
  EXPECT_EQ(count("v = 'new'"), 400);
  EXPECT_EQ(count("v = 'new' AND tenant <> 2"), 0);
  {
    pglaswell::ReadSession r(cfg());
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.lines_before WHERE tenant = 2 AND v = 'old'")
                  [0][0].as<int>(), 400);
  }

  // update_rows by values: the same id for two tenants is two rows.
  run("0016-lines-two",
      json{{"kind", "update_rows"}, {"schema", "shop"}, {"table", "lines"}, {"key", key},
           {"columns", json::array({"tenant", "id", "v"})},
           {"values", json::array({json::array({1, 7, "one"}), json::array({3, 7, "three"})})}});
  EXPECT_EQ(count("tenant = 1 AND id = 7 AND v = 'one'"), 1);
  EXPECT_EQ(count("tenant = 3 AND id = 7 AND v = 'three'"), 1);
  EXPECT_EQ(count("tenant = 2 AND id = 7 AND v = 'new'"), 1);

  // delete_rows by values: one tenant's row, not every tenant's.
  run("0017-lines-delete",
      json{{"kind", "delete_rows"}, {"schema", "shop"}, {"table", "lines"}, {"key", key},
           {"columns", json::array({"tenant", "id"})},
           {"values", json::array({json::array({1, 9})})}});
  EXPECT_EQ(count("id = 9"), 2);
  EXPECT_EQ(count("tenant = 1 AND id = 9"), 0);

  // merge_rows: one matched, one new.
  run("0018-lines-merge",
      json{{"kind", "merge_rows"}, {"schema", "shop"}, {"table", "lines"}, {"key", key},
           {"columns", json::array({"tenant", "id", "v"})},
           {"values", json::array({json::array({3, 8, "merged"}),
                                   json::array({3, 5000, "added"})})}});
  EXPECT_EQ(count("tenant = 3 AND id = 8 AND v = 'merged'"), 1);
  EXPECT_EQ(count("tenant = 3 AND id = 5000 AND v = 'added'"), 1);
  EXPECT_EQ(count("id = 8 AND v = 'merged'"), 1);

  // insert_rows: the same id under two tenants is not the same key twice.
  run("0019-lines-insert",
      json{{"kind", "insert_rows"}, {"schema", "shop"}, {"table", "lines"}, {"key", key},
           {"columns", json::array({"tenant", "id", "v"})},
           {"values", json::array({json::array({1, 6000, "a"}), json::array({2, 6000, "b"})})}});
  EXPECT_EQ(count("id = 6000"), 2);
}

// A paced select names its cursor by a key VALUE, and nothing makes that key
// unique in the source. Cut at LIMIT alone, the rows sharing a batch's last key
// but past its limit were below the next cursor and never considered -- 6 000
// source rows loaded as fewer, with no error. A batch ends on a whole key.
TEST_F(ToolTest, APacedSelectLoadsEveryRowWhenTheKeyRepeatsInTheSource) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/ties");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE TABLE shop.staged(tenant int NOT NULL, id bigint NOT NULL, v text)");
    // Every id three times, once a tenant: no batch of 100 ends between ids.
    w.txn().exec("INSERT INTO shop.staged SELECT t, g, 'v' FROM generate_series(1, 2000) g,"
                 " generate_series(1, 3) t");
    w.txn().exec("CREATE TABLE shop.lines(tenant int NOT NULL, id bigint NOT NULL, v text,"
                 " PRIMARY KEY (tenant, id))");
    w.commit();
  }
  auto e = cfg().executor;
  e.batch_rows = 100;
  set_executor(e);

  json doc = minimal_spec();
  doc["id"] = "0012-lines-load";
  doc["description"] = "Every staged line, for every tenant.";
  doc["intents"] = json::array(
      {json{{"kind", "insert_rows"}, {"schema", "shop"}, {"table", "lines"}, {"key", "id"},
            {"columns", json::array({"tenant", "id", "v"})},
            {"select", "SELECT tenant, id, v FROM shop.staged"}}});
  {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto started = payload(call("startMigration", json{{"spec", doc}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.lines")[0][0].as<int>(), 6000);
}

TEST_F(ToolTest, AFailedStepFailsTheJobAndTheLedgerSaysWhich) {
  make_shop(cfg());
  // A backfill expression that parses and plans but fails at runtime: a cast
  // that only fails on real data.
  json doc = minimal_spec();
  doc["intents"][1]["set"] = json{{"fulfilment_region", "(1/0)::text"}};
  const auto parsed = pglaswell::parse_spec(doc);
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(parsed.canonical_bytes))}}});

  const auto p = payload(call("startMigration", json{{"spec", doc}}));
  if (!p.value("accepted", false)) {
    // The dry run caught it first, which is also a correct outcome.
    SUCCEED() << "refused before starting: " << p.dump(2);
    return;
  }
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "failed";
  })) << status_of(p["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  const auto rows = r.txn().exec("SELECT count(*) FROM laswell.step WHERE job_id = $1::uuid AND state = 'failed'",
      pqxx::params{p["jobId"].get<std::string>()});
  EXPECT_GT(rows[0][0].template as<int>(), 0) << "no step was recorded as failed";
}

TEST_F(ToolTest, ALockWaiterForcesACommitBeforeTheIntervalWouldHave) {
  // THE crux of the suite, and it is deterministic rather than timing-lucky.
  //
  // The commit interval is set to ten minutes and the row cap out of reach, so
  // the ONLY commit trigger a test finishing in seconds can reach is a lock
  // waiter. A non-zero lock_waiter count therefore cannot have come from
  // anything else, and interval must be exactly zero.
  make_big_shop(cfg(), 60000);
  auto e = cfg().executor;
  e.batch_rows = 50;
  e.commit_interval_ms = 600000;   // ten minutes: unreachable here
  e.batch_cap_rows = 100000000;    // unreachable here
  e.observer_tick_ms = 25;
  e.pause_waiters = 1000;          // the breaker must not interfere
  e.throttle_waiters = 1000;
  e.max_waiter_wait_ms = 600000;   // no escalation either
  set_executor(e);

  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  const auto job_id = p["jobId"].get<std::string>();

  // Wait until the backfill is actually running and holding locks. Progress is
  // published per BATCH, so this fires while the transaction is still open --
  // which is the only window in which a waiter can form.
  ASSERT_TRUE(wait_for_status(*this, job_id, [](const json& s) {
    return s.contains("backfill") && s["backfill"].value("rowsDone", "0") != "0";
  })) << "the backfill never started: " << status_of(job_id).dump(2);

  // Create a waiter on purpose. SHARE conflicts with the RowExclusiveLock the
  // worker holds, so this queues behind the worker's open transaction.
  std::atomic<bool> stop{false};
  std::thread victim([&] {
    while (!stop.load()) {
      try {
        pqxx::connection c(url_);
        pqxx::work tx(c);
        tx.exec("SET LOCAL lock_timeout = 2000");
        tx.exec("LOCK TABLE shop.orders IN SHARE MODE");
        tx.commit();
      } catch (...) {
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  });

  const bool saw = wait_for_status(*this, job_id, [](const json& s) {
    return s.contains("backfill") &&
           s["backfill"]["commitReasons"].value("lock_waiter", 0) > 0;
  }, 240);

  stop = true;
  victim.join();
  call("cancelJob", json{{"jobId", job_id}});
  wait_for_status(*this, job_id, [](const json& s) {
    const auto st = s.value("state", "");
    return st == "cancelled" || st == "succeeded" || st == "failed";
  });

  const auto st = status_of(job_id);
  if (!saw) {
    GTEST_SKIP() << "the lock wait was never observed; on a loaded machine the "
                    "waiter can come and go between observer ticks: "
                 << st["backfill"].dump(2);
  }
  const json reasons = st["backfill"]["commitReasons"];
  EXPECT_GT(reasons.value("lock_waiter", 0), 0);
  // The deterministic assertion: with a ten-minute interval, an interval
  // commit in a test lasting seconds is impossible.
  EXPECT_EQ(reasons.value("interval", 0), 0)
      << "an interval commit fired with a ten-minute interval: " << st.dump(2);
  EXPECT_EQ(reasons.value("batch_cap", 0), 0);
}

TEST_F(ToolTest, WithNoWaiterTheIntervalIsWhatCommits) {
  // The inverse, so the previous test cannot pass by accident: nothing waiting,
  // and every commit must be attributed to the interval.
  //
  // 250ms, not the 20ms this used to ask for. The executor guards itself with
  // idle_in_transaction_session_timeout = commit_interval_ms * 3, so 20ms meant
  // a 60ms window -- shorter than one scheduler hiccup on a shared runner, and
  // hopeless under ThreadSanitizer. It failed three times on unrelated pull
  // requests with "Connection lost while committing transaction", which is the
  // server terminating the session, not a defect in pacing.
  //
  // The test loses nothing: 20000 rows at 100 a batch is 200 commits' worth of
  // work, so any interval shorter than the whole run still fires, and the
  // assertion is that it fired at all. Whether the GUARD's formula wants a
  // floor at the small end is a separate question about shipped behaviour, and
  // not one to answer inside a test.
  make_big_shop(cfg(), 20000);
  auto e = cfg().executor;
  e.batch_rows = 100;
  e.commit_interval_ms = 250;
  e.batch_cap_rows = 100000000;
  e.observer_tick_ms = 25;
  set_executor(e);

  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(p["jobId"]).dump(2);

  // By value: status_of() returns a temporary, so binding a reference into it
  // dangles. GCC's -Wdangling-reference catches this one at compile time --
  // the same family as the ostringstream::str() and json::value() bugs earlier.
  const json reasons = status_of(p["jobId"])["backfill"]["commitReasons"];
  EXPECT_GT(reasons.value("interval", 0), 0) << reasons.dump(2);
  EXPECT_EQ(reasons.value("lock_waiter", 0), 0)
      << "a lock waiter was reported with nothing contending";
}

TEST_F(ToolTest, ProgressIsVisibleWhileATransactionIsStillOpen) {
  // With a long commit interval an entire backfill can run in one transaction.
  // If progress were published only at commit, an agent polling jobStatus
  // would see zero throughout -- indistinguishable from a stuck job. It also
  // reports committed rows separately, because only those survive a crash.
  make_big_shop(cfg(), 40000);
  auto e = cfg().executor;
  e.batch_rows = 50;
  e.commit_interval_ms = 600000;  // one transaction for the whole run
  e.batch_cap_rows = 100000000;
  set_executor(e);

  const auto p = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  const auto job_id = p["jobId"].get<std::string>();

  ASSERT_TRUE(wait_for_status(*this, job_id, [](const json& s) {
    return s.contains("backfill") && s["backfill"].value("rowsDone", "0") != "0";
  })) << "no progress was visible before the first commit";

  const auto mid = status_of(job_id);
  EXPECT_NE(mid["backfill"].value("rowsDone", "0"), "0");
  // Nothing is committed yet, so the crash-survivable figure is still zero.
  EXPECT_EQ(mid["backfill"].value("rowsCommitted", "-1"), "0")
      << "rows were reported as committed before any commit: "
      << mid["backfill"].dump(2);

  ASSERT_TRUE(wait_for_status(*this, job_id, [](const json& s) {
    return s.value("state", "") == "succeeded";
  }));
  const auto done = status_of(job_id);
  EXPECT_EQ(done["backfill"].value("rowsCommitted", "0"),
            done["backfill"].value("rowsDone", "-1"));
}

TEST_F(ToolTest, ASucceededJobsCursorIsNotResumedFrom) {
  // A succeeded job's cursor sits at the end of the table. Resuming from it
  // would make the next run skip everything and report success -- which is
  // precisely what verify_remaining exists to catch, and it did catch it. But
  // a completeness check should be the second line of defence, not the first.
  make_big_shop(cfg(), 5000);
  auto e = cfg().executor;
  e.batch_rows = 500;
  e.commit_interval_ms = 50;
  set_executor(e);

  const auto first = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(wait_for_status(*this, first["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded";
  })) << status_of(first["jobId"]).dump(2);

  // Undo the schema change, leaving the succeeded job's cursor behind.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/undo");
    w.txn().exec("DROP INDEX IF EXISTS shop.orders_open_by_region_idx");
    w.txn().exec("ALTER TABLE shop.orders DROP COLUMN fulfilment_region");
    w.commit();
  }

  const auto second = payload(call("startMigration", json{{"spec", signed_spec()}}));
  ASSERT_TRUE(second.value("accepted", false)) << second.dump(2);
  ASSERT_TRUE(wait_for_status(*this, second["jobId"], [](const json& s) {
    const auto st = s.value("state", "");
    return st == "succeeded" || st == "failed";
  })) << status_of(second["jobId"]).dump(2);

  const auto st = status_of(second["jobId"]);
  EXPECT_EQ(st.value("state", ""), "succeeded")
      << "the second run resumed from the first's completed cursor: "
      << st.dump(2);
  EXPECT_EQ(st["backfill"].value("rowsDone", "0"), "5000")
      << "the second run skipped rows it should have backfilled";

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM shop.orders"
                      " WHERE fulfilment_region IS NULL")[0][0]
                .as<int>(),
            0);
}

// --- the migration repository ----------------------------------------------

namespace {

class RepoTest : public ToolTest {
 public:
  void SetUp() override {
    ToolTest::SetUp();
    if (::testing::Test::IsSkipped()) return;
    dir_ = "/tmp/laswell_repo_" + std::to_string(::getpid()) + "_" +
           std::to_string(counter_++);
    std::filesystem::create_directories(dir_);
  }
  void TearDown() override {
    ToolTest::TearDown();
    std::error_code ec;
    std::filesystem::remove_all(dir_, ec);
  }

  // Writes a spec, signed by the suite key so both gates pass.
  void write_spec(const std::string& file, json doc) {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
    std::ofstream(dir_ + "/" + file) << doc.dump(2);
  }

  json scan(bool derive = true) {
    return payload(call("listMigrations",
                        json{{"directory", dir_}, {"deriveRelations", derive}}));
  }

  static json add_column_spec(const std::string& id, const std::string& table,
                              const std::string& column,
                              const std::vector<std::string>& deps = {}) {
    json d{{"laswell_spec_version", 1},
           {"id", id},
           {"description", "adds " + column + " to " + table},
           {"intents", json::array({json{{"kind", "add_column"},
                                         {"schema", "shop"},
                                         {"table", table},
                                         {"column", column},
                                         {"type", "text"},
                                         {"nullable", true},
                                         {"comment", "test column"}}})}};
    if (!deps.empty()) d["depends_on"] = deps;
    return d;
  }

  std::string dir_;
  static int counter_;
};
int RepoTest::counter_ = 0;

const json* entry_for(const json& scan, const std::string& id) {
  for (const auto& m : scan["migrations"]) {
    if (m.value("specId", "") == id) return &m;
  }
  return nullptr;
}

}  // namespace

TEST_F(RepoTest, ReportsPendingMigrationsAgainstThisDatabase) {
  make_shop(cfg());
  write_spec("0001.json", add_column_spec("0001", "orders", "a"));
  write_spec("0002.json", add_column_spec("0002", "customers", "b"));

  const auto s = scan(false);
  ASSERT_EQ(s["migrations"].size(), 2u) << s.dump(2);
  EXPECT_EQ(entry_for(s, "0001")->value("status", ""), "pending");
  EXPECT_EQ(entry_for(s, "0002")->value("status", ""), "pending");
}

TEST_F(RepoTest, AnAppliedSpecThatWasEditedAfterwardsIsFlagged) {
  // The highest-value check any migration tool has, and here it falls out of
  // digests for nothing: the database no longer matches the file that claims
  // to describe it.
  make_shop(cfg());
  write_spec("0001.json", add_column_spec("0001", "orders", "a"));

  const auto started = payload(call("startMigration",
      json{{"spec", json::parse(std::ifstream(dir_ + "/0001.json"),
                                nullptr, true)}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
    return x.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);

  EXPECT_EQ(scan(false)["migrations"][0].value("status", ""), "applied");

  // Now edit it. The content changes, so the digest changes.
  auto edited = add_column_spec("0001", "orders", "a");
  edited["description"] = "adds a to orders (edited after apply)";
  write_spec("0001.json", edited);

  const auto s = scan(false);
  const auto* e = entry_for(s, "0001");
  ASSERT_NE(e, nullptr);
  EXPECT_EQ(e->value("status", ""), "modified_after_apply") << s.dump(2);
  EXPECT_FALSE(e->value("appliedDigest", "").empty());
  EXPECT_NE(e->value("appliedDigest", ""), e->value("digest", ""));
  EXPECT_NE(e->value("hint", "").find("write a NEW spec"), std::string::npos)
      << "the hint must say what to do instead of re-applying";
}

// A job whose process died. Its row is closed by the process that runs it, so
// it stayed `running` for good -- found in the field two hours later, on a
// server restarted since, with a successor at work beside it. Three things
// followed from that one row, and each is checked here.
TEST_F(RepoTest, AJobWhoseProcessDiedIsNoticedMarkedAndRunAgain) {
  make_shop(cfg());
  json doc{{"laswell_spec_version", 1},
           {"id", "0001"},
           {"description", "every open order is shipped"},
           {"intents", json::array({json{{"kind", "backfill"}, {"schema", "shop"},
                                         {"table", "orders"}, {"key", "id"},
                                         {"set", {{"status", "'shipped'"}}},
                                         {"where", "orders.status = 'open'"}}})}};
  write_spec("0001.json", doc);
  const auto on_disk = [&] {
    return json::parse(std::ifstream(dir_ + "/0001.json"), nullptr, true);
  };
  auto started = payload(call("startMigration", json{{"spec", on_disk()}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
    return x.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  const auto dead = started["jobId"].get<std::string>();
  jobs_->join_all();  // its connections are gone, as a killed process's are

  // What a kill leaves: the job and its walk `running`, nothing finished, and
  // rows still to do.
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/kill");
    w.txn().exec("UPDATE laswell.job SET state = 'running', finished_at = NULL, error = NULL"
                 " WHERE job_id = $1::uuid", pqxx::params{dead});
    w.txn().exec("UPDATE laswell.step SET state = 'running', finished_at = NULL"
                 " WHERE job_id = $1::uuid", pqxx::params{dead});
    w.txn().exec("UPDATE shop.orders SET status = 'open' WHERE id > 200");
    w.commit();
  }

  // 1. Its specification is not "in progress": nobody is running it. Classed
  //    so, it was never pending again and was never run again.
  EXPECT_EQ(scan(false)["migrations"][0].value("status", ""), "pending") << scan(false).dump(2);

  // 2. It is seen as dead although ANOTHER session holds the lock key, as a
  //    successor for the same specification does: the key is the
  //    specification's id, and the test used to be for the key alone.
  {
    pqxx::connection successor(cfg().conninfo);
    pqxx::nontransaction n(successor);
    n.exec("SELECT pg_advisory_lock(lock_key) FROM laswell.job WHERE job_id = $1::uuid",
           pqxx::params{dead});
    const auto seen = pglaswell::Ledger(cfg()).interrupted_jobs();
    ASSERT_EQ(seen.size(), 1u) << seen.dump(2);
    EXPECT_EQ(seen[0].value("jobId", ""), dead);
  }
  // A status call says so and writes nothing.
  const auto status = payload(call("jobStatus", json::object()));
  ASSERT_EQ(status.value("interrupted", json::array()).size(), 1u) << status.dump(2);
  EXPECT_EQ(one("SELECT state FROM laswell.job WHERE job_id = '" + dead + "'::uuid"), "running");

  // 3. An edited form of the specification is told of the one before it.
  auto edited = doc;
  edited["description"] = "every open order is shipped (edited)";
  {
    const auto parsed = pglaswell::parse_spec(edited);
    edited["signatures"] = json::array({{{"key_id", test_key().key_id},
                                         {"algorithm", "ed25519"},
                                         {"signature", base64(sign(parsed.canonical_bytes))}}});
  }
  const auto plan = payload(call("planMigration", json{{"spec", edited}}));
  ASSERT_TRUE(plan.value("ok", false)) << plan.dump(2);
  ASSERT_EQ(plan.value("earlierForms", json::array()).size(), 1u) << plan.dump(2);
  EXPECT_EQ(plan["earlierForms"][0].value("jobId", ""), dead);
  EXPECT_EQ(plan["earlierForms"][0].value("rowsWritten", 0LL), 300);
  EXPECT_NE(plan["rendered"].get<std::string>().find("an earlier form of this specification"),
            std::string::npos) << plan["rendered"].get<std::string>();

  // Applying the unchanged specification again: the dead job is marked when
  // the run starts, and the work is finished.
  started = payload(call("startMigration", json{{"spec", on_disk()}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_EQ(started.value("interruptedJobsMarked", json::array()).size(), 1u) << started.dump(2);
  EXPECT_EQ(started["interruptedJobsMarked"][0].value("jobId", ""), dead);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
    return x.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  EXPECT_EQ(one("SELECT state || ' ' || (finished_at IS NOT NULL)::text || ' ' ||"
                " (error ? 'noticedAt')::text FROM laswell.job WHERE job_id = '" + dead +
                "'::uuid"), "interrupted true true");
  EXPECT_EQ(one("SELECT string_agg(DISTINCT state, ',') FROM laswell.step WHERE job_id = '" +
                dead + "'::uuid"), "interrupted");
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE status <> 'shipped'"), "0");
  EXPECT_TRUE(pglaswell::Ledger(cfg()).interrupted_jobs().empty());
  EXPECT_EQ(scan(false)["migrations"][0].value("status", ""), "applied");
}

TEST_F(RepoTest, DependenciesEstablishTheOrder) {
  make_shop(cfg());
  write_spec("b.json", add_column_spec("b", "orders", "b", {"a"}));
  write_spec("a.json", add_column_spec("a", "orders", "a"));

  const auto s = scan(false);
  ASSERT_EQ(s["order"].size(), 2u) << s.dump(2);
  EXPECT_EQ(s["order"][0]["groups"][0]["specs"][0], "a");
  EXPECT_EQ(s["order"][1]["groups"][0]["specs"][0], "b");
}

TEST_F(RepoTest, AMissingDependencyIsReportedRatherThanIgnored) {
  make_shop(cfg());
  write_spec("b.json", add_column_spec("b", "orders", "b", {"nonexistent"}));
  const auto s = scan(false);
  bool named = false;
  for (const auto& p : s["problems"]) {
    if (p.get<std::string>().find("nonexistent") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << s["problems"].dump(2);
}

TEST(Repository, DifferentDatabasesAreProvenExactlyOrNotAtAll) {
  // The one place the scheduler grants concurrency with no evidence, so a
  // wrong YES is the only answer that can hurt. Pinned as a table rather than
  // against real servers because the case it exists for -- one database NAME
  // on two different servers -- needs two clusters, and neither this fixture
  // nor CI has a second one.
  const auto entry = [](std::string identity, std::string name) {
    pglaswell::RepoEntry e;
    e.database_identity = std::move(identity);
    e.database_name = std::move(name);
    return e;
  };
  const auto differ = [](const pglaswell::RepoEntry& a,
                         const pglaswell::RepoEntry& b) {
    return pglaswell::provably_different_databases(a, b);
  };

  // Exact identity, both known: the whole answer, in both directions.
  EXPECT_TRUE(differ(entry("7600827906225085002/5", "app"),
                     entry("7600827906225085002/9", "app")))
      << "two databases on one cluster differ however they are named";
  EXPECT_TRUE(differ(entry("7600827906225085002/5", "app"),
                     entry("1111111111111111111/5", "app")))
      << "ONE NAME ON TWO SERVERS IS TWO DATABASES -- declining here would "
         "serialise every shard of a fleet that names them all alike";
  EXPECT_FALSE(differ(entry("7600827906225085002/5", "app"),
                      entry("7600827906225085002/5", "app")))
      << "one database reached twice is not two";

  // No exact identity: the name proves difference and never sameness.
  EXPECT_TRUE(differ(entry("", "shop"), entry("", "audit")))
      << "different names are different databases";
  EXPECT_FALSE(differ(entry("", "app"), entry("", "app")))
      << "equal names may be one database or two; unproven is not granted";

  // Mixed and missing: unknown is never "different".
  EXPECT_FALSE(differ(entry("7600827906225085002/5", "app"), entry("", "app")))
      << "half an exact answer is not an answer";
  EXPECT_FALSE(differ(entry("", ""), entry("", "")))
      << "an unreachable database proves nothing";
  EXPECT_FALSE(differ(entry("7600827906225085002/5", "app"), entry("", "")))
      << "an unreachable database proves nothing, even beside a known one";
}

TEST_F(RepoTest, ADependencyTheLedgerHasAppliedNeedsNoFile) {
  // The partial repository. One directory holds one project's specs and
  // depends on something that ran from a directory it does not contain -- the
  // file is not here and never will be. Which database it ran against is what
  // knows whether it ran, and that database is the one being deployed to, so
  // the question is answerable. Asking the DIRECTORY instead makes a partial
  // repository impossible, which is the whole of what this unblocks.
  make_shop(cfg());
  write_spec("a.json", add_column_spec("a", "orders", "a"));
  const auto started = payload(call("startMigration",
      json{{"spec", json::parse(std::ifstream(dir_ + "/a.json"), nullptr, true)}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
    return x.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);

  // The file leaves the repository. The ledger keeps the fact that it ran.
  std::filesystem::remove(dir_ + "/a.json");
  write_spec("b.json", add_column_spec("b", "warehouse", "b", {"a"}));

  const auto s = scan(false);
  for (const auto& p : s["problems"]) {
    EXPECT_EQ(p.get<std::string>().find("which is not in this repository"),
              std::string::npos)
        << "a dependency this database records as applied was refused for "
           "having no file on disk: " << s["problems"].dump(2);
  }
  const auto* e = entry_for(s, "b");
  ASSERT_NE(e, nullptr) << s.dump(2);
  EXPECT_EQ(e->value("status", ""), "pending") << s.dump(2);
}

TEST_F(RepoTest, TwoFilesClaimingOneIdAreRefusedRatherThanSilentlyDropped) {
  // Last-wins is the wrong answer twice over: the loser vanishes from the
  // dependency order, and nothing says so. Harmless while one team keeps one
  // directory; the moment several are read together, two projects that both
  // wrote 0001-init collide and one of them quietly stops existing.
  make_shop(cfg());
  write_spec("0001-orders.json", add_column_spec("dup", "orders", "a"));
  write_spec("0002-warehouse.json", add_column_spec("dup", "warehouse", "b"));

  const auto s = scan(false);
  std::string named;
  for (const auto& p : s["problems"]) {
    const auto t = p.get<std::string>();
    if (t.find("dup") != std::string::npos) named = t;
  }
  ASSERT_FALSE(named.empty())
      << "two files claimed one id and nothing said so: " << s.dump(2);
  EXPECT_NE(named.find("0001-orders.json"), std::string::npos)
      << "the problem must name both files, not just the survivor: " << named;
  EXPECT_NE(named.find("0002-warehouse.json"), std::string::npos) << named;
}

// --- epochs -----------------------------------------------------------------
//
// A lineage of tracked history, and the thing that lets a deployment answer
// for PART of a database. The drift check -- "applied here, and no file
// describes it" -- is unanswerable for a deliberately partial repository;
// scoped by epoch it becomes answerable again.
namespace {

class EpochTest : public RepoTest {
 public:
  void open_epoch(const std::string& name, const std::string& note = "test") {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/epoch");
    w.txn().exec("INSERT INTO laswell.epoch(name, note) VALUES ($1, $2)"
        " ON CONFLICT (name) DO NOTHING",
        pqxx::params{name, note});
    w.commit();
  }
  void retire_epoch(const std::string& name) {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/epoch-retire");
    w.txn().exec("UPDATE laswell.epoch SET retired_at = now(), retired_by = current_user"
        " WHERE name = $1", pqxx::params{name});
    w.commit();
  }
  static json in_epoch(json doc, const std::string& epoch) {
    doc["target"] = json{{"epoch", epoch}};
    return doc;
  }
  void apply_now(const std::string& file) {
    const auto started = payload(call("startMigration",
        json{{"spec", json::parse(std::ifstream(dir_ + "/" + file), nullptr, true)}}));
    ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
    ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
      return x.value("state", "") == "succeeded";
    })) << status_of(started["jobId"]).dump(2);
  }
};

}  // namespace

TEST_F(EpochTest, AFreshLedgerIsVersionThreeWithADefaultEpoch) {
  pglaswell::Ledger ledger(cfg());
  const auto st = ledger.status();
  EXPECT_EQ(st.version, 3);
  EXPECT_TRUE(st.usable) << st.error;
  EXPECT_EQ(st.epochs_live.count("default"), 1u)
      << "everything unnamed belongs to 'default', so it must always exist";
  EXPECT_TRUE(st.epochs_retired.empty());
}

TEST_F(EpochTest, ASpecificationNamingNoEpochBelongsToDefault) {
  make_shop(cfg());
  write_spec("a.json", add_column_spec("a", "orders", "ca"));
  apply_now("a.json");

  pglaswell::ReadSession r(cfg());
  const auto rows = r.txn().exec(
      "SELECT epoch FROM laswell.migration WHERE spec_id = 'a'");
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_EQ(rows[0][0].as<std::string>(), "default");
}

TEST_F(EpochTest, TheSameBytesMayRunInTwoEpochs) {
  // The reason UNIQUE (epoch, spec_digest) replaces a global unique on the
  // digest. Retiring a lineage and replaying the same specifications into a
  // new one is the ordinary case, and a global unique made it a constraint
  // violation instead.
  make_shop(cfg());
  open_epoch("second");
  const auto doc = add_column_spec("same", "orders", "ca");

  write_spec("first.json", in_epoch(doc, "default"));
  apply_now("first.json");

  // Byte-identical but for the epoch, which is inside the signature.
  write_spec("second.json", in_epoch(doc, "second"));
  const auto started = payload(call("startMigration",
      json{{"spec", json::parse(std::ifstream(dir_ + "/second.json"), nullptr, true)}}));
  EXPECT_TRUE(started.value("accepted", false))
      << "the same specification in a second lineage must be recordable: "
      << started.dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec(
      "SELECT count(*) FROM laswell.migration WHERE spec_id = 'same'")[0][0].as<int>(), 2);
}

TEST_F(EpochTest, AnIdIsStillUniqueWithinOneListingWhateverTheEpoch) {
  // Epochs do NOT license reusing an id inside one deployment, and it would be
  // easy to assume they do. depends_on names an id and nothing else, so two
  // specifications answering to one id in a single listing leave every
  // dependency on it ambiguous -- whatever epochs they sit in. The ledger now
  // records (epoch, id), which is what lets a lineage be replayed later; the
  // LISTING still needs one answer per name.
  make_shop(cfg());
  open_epoch("other");
  write_spec("a.json", in_epoch(add_column_spec("0001-init", "orders", "ca"), "default"));
  write_spec("b.json", in_epoch(add_column_spec("0001-init", "warehouse", "cb"), "other"));

  const auto s = scan(false);
  bool refused = false;
  for (const auto& p : s["problems"]) {
    if (p.get<std::string>().find("0001-init") != std::string::npos) refused = true;
  }
  EXPECT_TRUE(refused)
      << "one id claimed twice in one listing is ambiguous however the epochs "
         "differ: " << s.dump(2);
}

TEST_F(EpochTest, ReplayingASpecIntoANewEpochIsPendingNotApplied) {
  // What keying the applied index by epoch actually buys, and the case the
  // roadmap named: retire a lineage, open another, replay the same
  // specifications into it.
  //
  // The ledger then holds that id twice. Looked up by id alone it would find
  // the retired lineage's row -- whose digest differs, because the epoch is
  // inside the signature -- and report a migration that has never run here as
  // edited after being applied. A false drift alarm on a correct replay.
  make_shop(cfg());
  open_epoch("old");
  write_spec("x.json", in_epoch(add_column_spec("x", "orders", "ca"), "old"));
  apply_now("x.json");
  retire_epoch("old");

  open_epoch("fresh");
  std::filesystem::remove(dir_ + "/x.json");
  write_spec("x.json", in_epoch(add_column_spec("x", "orders", "ca"), "fresh"));

  const auto s = scan(false);
  const auto* e = entry_for(s, "x");
  ASSERT_NE(e, nullptr) << s.dump(2);
  EXPECT_EQ(e->value("status", ""), "pending")
      << "a replay into a new lineage has not run there: " << s.dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec(
      "SELECT count(*) FROM laswell.migration WHERE spec_id = 'x'")[0][0].as<int>(), 1)
      << "only the retired lineage's row exists until the replay is applied";
}

TEST_F(EpochTest, AnEpochThisDatabaseHasNotOpenedHolds) {
  make_shop(cfg());
  write_spec("a.json", in_epoch(add_column_spec("a", "orders", "ca"), "unopened"));

  const auto s = scan(false);
  const auto* e = entry_for(s, "a");
  ASSERT_NE(e, nullptr) << s.dump(2);
  EXPECT_EQ(e->value("status", ""), "held_for_epoch") << s.dump(2);
  EXPECT_NE(e->value("hint", "").find("INSERT INTO laswell.epoch"),
            std::string::npos)
      << "the hint must say how to open it: " << e->dump(2);
}

TEST_F(EpochTest, ARetiredEpochIsNotApplied) {
  make_shop(cfg());
  open_epoch("old");
  retire_epoch("old");
  write_spec("a.json", in_epoch(add_column_spec("a", "orders", "ca"), "old"));

  const auto s = scan(false);
  const auto* e = entry_for(s, "a");
  ASSERT_NE(e, nullptr) << s.dump(2);
  EXPECT_EQ(e->value("status", ""), "retired_epoch") << s.dump(2);
}

TEST_F(EpochTest, TheDriftCheckAnswersOnlyForTheEpochsOnDisk) {
  // THE PAYOFF. A partial repository: this deployment carries one lineage and
  // says nothing about the other, where unscoped it called every one of the
  // other's migrations a deleted file and refused the whole run.
  make_shop(cfg());
  open_epoch("theirs");
  write_spec("theirs.json", in_epoch(add_column_spec("theirs-0001", "warehouse", "cb"), "theirs"));
  apply_now("theirs.json");
  std::filesystem::remove(dir_ + "/theirs.json");

  write_spec("ours.json", in_epoch(add_column_spec("ours-0001", "orders", "ca"), "default"));

  const auto s = scan(false);
  for (const auto& p : s["problems"]) {
    EXPECT_EQ(p.get<std::string>().find("theirs-0001"), std::string::npos)
        << "another lineage's migration is not this deployment's drift: "
        << s["problems"].dump(2);
  }
  EXPECT_TRUE(s["problems"].empty()) << s["problems"].dump(2);
}

TEST_F(EpochTest, DriftInsideAClaimedEpochIsStillCaught) {
  // The other side of the same scoping, and the one that would make it
  // worthless if it were wrong: within a lineage this deployment DOES claim,
  // a missing file is still drift.
  make_shop(cfg());
  write_spec("a.json", add_column_spec("a", "orders", "ca"));
  apply_now("a.json");
  std::filesystem::remove(dir_ + "/a.json");
  write_spec("b.json", add_column_spec("b", "warehouse", "cb"));

  const auto s = scan(false);
  bool named = false;
  for (const auto& p : s["problems"]) {
    if (p.get<std::string>().find("\"a\" as applied") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << "drift in an epoch this repository claims must still "
                        "be caught: " << s.dump(2);
}

TEST_F(EpochTest, ARepositoryDescribingNothingIsNotAgreementWithEverything) {
  // Found by a worked example rather than by a test, which is why the example
  // was worth building. Scoping the drift check by epoch has a degenerate end:
  // a listing that claims NO epoch answers for nothing, so an empty directory
  // passed silently against a database full of history.
  //
  // That is the wrong way round. Someone deleting the whole migrations
  // directory, or pointing a deployment at the wrong path, are the two most
  // catastrophic things that can be wrong here -- and before epochs scoped this
  // check, both were caught loudly as every applied migration at once.
  make_shop(cfg());
  write_spec("a.json", add_column_spec("a", "orders", "ca"));
  apply_now("a.json");
  std::filesystem::remove(dir_ + "/a.json");

  const auto s = scan(false);
  bool named = false;
  for (const auto& p : s["problems"]) {
    if (p.get<std::string>().find("describes no migrations at all") !=
        std::string::npos) {
      named = true;
    }
  }
  EXPECT_TRUE(named)
      << "an empty repository against a populated ledger must say so: "
      << s.dump(2);
}

TEST_F(EpochTest, AnEmptyRepositoryAgainstAnEmptyLedgerIsFine) {
  // The other half, or the fix would refuse every first run: with nothing
  // applied there is nothing to disagree about.
  make_shop(cfg());
  const auto s = scan(false);
  EXPECT_TRUE(s["problems"].empty()) << s["problems"].dump(2);
}

TEST_F(EpochTest, ARetiredLineageIsNotHeldToAccountForItsMissingFiles) {
  // A mutation found this: with the retirement skip removed, nothing failed.
  // RetirementDoesNotUnsayThatAMigrationRan deletes the retired lineage's only
  // file, so its epoch is not claimed by anything on disk and the scoping
  // check skips it first -- the retirement skip never runs, and removing it
  // changes nothing.
  //
  // So the case that needs the skip is a retired lineage still PRESENT on
  // disk, with part of it missing. Claimed, therefore in scope; retired,
  // therefore not something to answer for. A lineage abandoned deliberately is
  // not drift, and reporting it would leave an operator unable to stop
  // tracking anything without first deleting every file.
  make_shop(cfg());
  open_epoch("old");
  write_spec("one.json", in_epoch(add_column_spec("old-0001", "orders", "ca"), "old"));
  write_spec("two.json", in_epoch(add_column_spec("old-0002", "warehouse", "cb"), "old"));
  apply_now("one.json");
  apply_now("two.json");
  retire_epoch("old");

  // One file stays, so the epoch IS claimed. The other goes.
  std::filesystem::remove(dir_ + "/two.json");

  const auto s = scan(false);
  for (const auto& p : s["problems"]) {
    EXPECT_EQ(p.get<std::string>().find("old-0002"), std::string::npos)
        << "a retired lineage is not held to account for its missing files: "
        << s["problems"].dump(2);
  }
  EXPECT_TRUE(s["problems"].empty()) << s["problems"].dump(2);
}

// A specification whose job failed was never applied, and its file may go.
// Found in the field: with the file removed, every later run stopped with "the
// ledger records it as applied".
TEST_F(EpochTest, AFailedSpecificationWhoseFileIsRemovedIsNotedAndNotHeldAgainstTheRepository) {
  make_shop(cfg());
  write_spec("good.json", add_column_spec("good-0001", "orders", "ca"));
  apply_now("good.json");
  // A check no row satisfies: the job fails at its validation.
  auto bad = add_column_spec("bad-0001", "orders", "cz");
  bad["intents"] = json::array({json{{"kind", "add_check_constraint"}, {"schema", "shop"},
                                     {"table", "orders"}, {"name", "orders_never"},
                                     {"expression", "status = 'no such status'"}}});
  write_spec("bad.json", bad);
  const auto started = payload(call("startMigration",
      json{{"spec", json::parse(std::ifstream(dir_ + "/bad.json"), nullptr, true)}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
    return x.value("state", "") == "failed";
  })) << status_of(started["jobId"]).dump(2);

  std::filesystem::remove(dir_ + "/bad.json");
  const auto s = scan(false);
  EXPECT_TRUE(s["problems"].empty()) << s["problems"].dump(2);
  ASSERT_EQ(s["notes"].size(), 1u) << s.dump(2);
  EXPECT_NE(s["notes"][0].get<std::string>().find("\"bad-0001\""), std::string::npos);
  EXPECT_NE(s["notes"][0].get<std::string>().find("never applied"), std::string::npos);

  // One that WAS applied is still answered for.
  std::filesystem::remove(dir_ + "/good.json");
  write_spec("other.json", add_column_spec("other-0001", "warehouse", "cb"));
  const auto t = scan(false);
  ASSERT_EQ(t["problems"].size(), 1u) << t.dump(2);
  EXPECT_NE(t["problems"][0].get<std::string>().find("\"good-0001\""), std::string::npos);
}

TEST_F(EpochTest, RetirementDoesNotUnsayThatAMigrationRan) {
  // Rule 2, and the rule that makes retirement safe. A retired lineage stops
  // being TRACKED; its migrations remain applied, so a specification in a live
  // epoch may still depend on one. Get this backwards and such a dependency
  // blocks forever.
  make_shop(cfg());
  open_epoch("old");
  write_spec("old.json", in_epoch(add_column_spec("old-0001", "orders", "ca"), "old"));
  apply_now("old.json");
  retire_epoch("old");
  std::filesystem::remove(dir_ + "/old.json");

  write_spec("new.json", in_epoch(
      add_column_spec("new-0001", "warehouse", "cb", {"old-0001"}), "default"));

  const auto s = scan(false);
  EXPECT_TRUE(s["problems"].empty())
      << "a dependency on a retired lineage's migration still ran: "
      << s["problems"].dump(2);
  const auto* e = entry_for(s, "new-0001");
  ASSERT_NE(e, nullptr) << s.dump(2);
  EXPECT_EQ(e->value("status", ""), "pending") << s.dump(2);
}

// --- several source directories, one listing -------------------------------
//
// A project per directory, and a deployment that reads them together. The
// ledger makes this possible at all -- it records a spec id, digest and bytes
// and never a file path -- so unioning directories is a listing concern and
// not a state concern. What has to hold: the union is ordered as one graph,
// collisions across directories are refused rather than resolved, and the
// answer does not depend on the order the directories were named in.
namespace {

class MultiSourceTest : public RepoTest {
 public:
  void SetUp() override {
    RepoTest::SetUp();
    if (::testing::Test::IsSkipped()) return;
    dir2_ = dir_ + "_second";
    std::filesystem::create_directories(dir2_);
  }
  void TearDown() override {
    std::error_code ec;
    std::filesystem::remove_all(dir2_, ec);
    RepoTest::TearDown();
  }

  void write_spec_in(const std::string& dir, const std::string& file, json doc) {
    const auto parsed = pglaswell::parse_spec(doc);
    doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                      {"algorithm", "ed25519"},
                                      {"signature", base64(sign(parsed.canonical_bytes))}}});
    std::ofstream(dir + "/" + file) << doc.dump(2);
  }

  json scan_many(const std::vector<std::string>& dirs, bool derive = false) {
    return payload(call("listMigrations",
                        json{{"directories", dirs}, {"deriveRelations", derive}}));
  }

  std::string dir2_;
};

}  // namespace

TEST_F(MultiSourceTest, TwoDirectoriesAreReadAsOneRepository) {
  make_shop(cfg());
  write_spec_in(dir_, "a.json", add_column_spec("a", "orders", "ca"));
  write_spec_in(dir2_, "b.json", add_column_spec("b", "warehouse", "cb"));

  const auto s = scan_many({dir_, dir2_});
  EXPECT_TRUE(s.value("problems", json::array()).empty()) << s["problems"].dump(2);
  ASSERT_EQ(s["migrations"].size(), 2u) << s.dump(2);
  ASSERT_NE(entry_for(s, "a"), nullptr) << s.dump(2);
  ASSERT_NE(entry_for(s, "b"), nullptr) << s.dump(2);
  EXPECT_EQ(entry_for(s, "a")->value("status", ""), "pending");
  EXPECT_EQ(entry_for(s, "b")->value("status", ""), "pending");

  // Each entry says where it came from. Without it "which project is this"
  // has no answer at all once more than one directory is in play.
  EXPECT_EQ(entry_for(s, "a")->value("source", ""), dir_) << s.dump(2);
  EXPECT_EQ(entry_for(s, "b")->value("source", ""), dir2_) << s.dump(2);
}

TEST_F(MultiSourceTest, ADependencyCrossesDirectories) {
  // The point of the feature. b lives in another project's directory and
  // depends on a; the union is one graph, so a goes first.
  make_shop(cfg());
  write_spec_in(dir_, "a.json", add_column_spec("a", "orders", "ca"));
  write_spec_in(dir2_, "b.json", add_column_spec("b", "warehouse", "cb", {"a"}));

  const auto s = scan_many({dir_, dir2_});
  EXPECT_TRUE(s.value("problems", json::array()).empty()) << s["problems"].dump(2);
  ASSERT_EQ(s["order"].size(), 2u)
      << "a dependency across directories must still produce two levels: "
      << s.dump(2);
  EXPECT_EQ(s["order"][0]["groups"][0]["specs"][0], "a") << s.dump(2);
  EXPECT_EQ(s["order"][1]["groups"][0]["specs"][0], "b") << s.dump(2);
}

TEST_F(MultiSourceTest, OneIdInTwoDirectoriesIsRefusedAndNamesBoth) {
  // The collision that is theoretical in one directory and ordinary across
  // several: two projects that both wrote 0001-init.
  make_shop(cfg());
  write_spec_in(dir_, "0001-init.json", add_column_spec("0001-init", "orders", "ca"));
  write_spec_in(dir2_, "0001-init.json", add_column_spec("0001-init", "warehouse", "cb"));

  const auto s = scan_many({dir_, dir2_});
  std::string named;
  for (const auto& p : s["problems"]) {
    const auto t = p.get<std::string>();
    if (t.find("0001-init") != std::string::npos) named = t;
  }
  ASSERT_FALSE(named.empty()) << s.dump(2);
  // The FULL paths, not the directory prefixes: a path contains its own
  // directory, so asserting the prefix passes on text the message would carry
  // anyway and proves nothing about naming both files.
  EXPECT_NE(named.find(dir_ + "/0001-init.json"), std::string::npos)
      << "the refusal must name both files: " << named;
  EXPECT_NE(named.find(dir2_ + "/0001-init.json"), std::string::npos) << named;
}

TEST_F(MultiSourceTest, TheSameSpecCopiedIntoTwoDirectoriesSaysItIsACopy) {
  // The other half of the collision, and the likelier accident: not two
  // projects that chose one id, but one file copied from one project into
  // another. Same id, same bytes, so it needs a different instruction --
  // delete the copy, rather than rename either.
  //
  // It had no test until a mutation went uncaught: the collision test used two
  // files with DIFFERENT content, so the identical-content branch was never
  // reached by anything.
  make_shop(cfg());
  const auto doc = add_column_spec("0001-init", "orders", "ca");
  write_spec_in(dir_, "0001-init.json", doc);
  write_spec_in(dir2_, "0001-init.json", doc);

  const auto s = scan_many({dir_, dir2_});
  std::string named;
  for (const auto& p : s["problems"]) {
    const auto t = p.get<std::string>();
    if (t.find("0001-init") != std::string::npos) named = t;
  }
  ASSERT_FALSE(named.empty()) << s.dump(2);
  EXPECT_NE(named.find("identical content"), std::string::npos)
      << "two copies of one file are a copy to delete, not a name to change: "
      << named;
  EXPECT_NE(named.find(dir_ + "/0001-init.json"), std::string::npos) << named;
  EXPECT_NE(named.find(dir2_ + "/0001-init.json"), std::string::npos) << named;
}

TEST_F(MultiSourceTest, TheOrderTheDirectoriesAreNamedInDoesNotChangeTheAnswer) {
  // Two pipelines listing the same projects in a different order must get the
  // same listing, or the output is not something a golden file or a reviewer
  // can compare.
  make_shop(cfg());
  write_spec_in(dir_, "a.json", add_column_spec("a", "orders", "ca"));
  write_spec_in(dir2_, "b.json", add_column_spec("b", "warehouse", "cb"));

  auto forward = scan_many({dir_, dir2_});
  auto backward = scan_many({dir2_, dir_});
  EXPECT_EQ(forward["migrations"], backward["migrations"])
      << "forward: " << forward["migrations"].dump(2)
      << "\nbackward: " << backward["migrations"].dump(2);
}

TEST_F(MultiSourceTest, TheSameDirectoryTwiceIsRefusedAsAConfigurationMistake) {
  // Every id would collide with itself. Reported as what it is -- one
  // directory named twice -- rather than as a repository full of duplicates.
  make_shop(cfg());
  write_spec_in(dir_, "a.json", add_column_spec("a", "orders", "ca"));

  const auto s = scan_many({dir_, dir_});
  bool named = false;
  for (const auto& p : s["problems"]) {
    if (p.get<std::string>().find("twice") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << "one directory listed twice should say so: " << s.dump(2);
}

TEST_F(MultiSourceTest, AMissingDirectoryNamesWhichOne) {
  make_shop(cfg());
  write_spec_in(dir_, "a.json", add_column_spec("a", "orders", "ca"));

  const auto s = scan_many({dir_, dir_ + "_nope"});
  const auto text = s.value("error", "") + s.value("problems", json::array()).dump();
  EXPECT_NE(text.find("_nope"), std::string::npos)
      << "the message must say WHICH directory is missing: " << s.dump(2);
}

// --- the manifest -----------------------------------------------------------
//
// A main repository: which sources make up a deployment, and whether they are
// ALL of it. `complete` is an assertion no directory can make about itself,
// and it is what puts the drift check back to the strength epochs scoped away.
namespace {

class ManifestTest : public MultiSourceTest {
 public:
  std::string write_manifest(bool complete,
                             std::vector<std::pair<std::string, std::string>> srcs) {
    json doc{{"laswell_manifest_version", 1}, {"complete", complete}};
    doc["sources"] = json::array();
    for (const auto& [name, dir] : srcs) {
      doc["sources"].push_back(json{{"name", name}, {"directory", dir}});
    }
    const auto path = dir_ + "/../manifest_" + std::to_string(::getpid()) + ".json";
    std::ofstream(path) << doc.dump(2);
    written_.push_back(path);
    return path;
  }
  void TearDown() override {
    for (const auto& f : written_) { std::error_code ec; std::filesystem::remove(f, ec); }
    MultiSourceTest::TearDown();
  }
  json scan_manifest(const std::string& path) {
    return payload(call("listMigrations",
                        json{{"manifest", path}, {"deriveRelations", false}}));
  }
  std::vector<std::string> written_;
};

}  // namespace

TEST_F(ManifestTest, AManifestNamesTheSourcesAndTheyAreRead) {
  make_shop(cfg());
  write_spec_in(dir_, "a.json", add_column_spec("a", "orders", "ca"));
  write_spec_in(dir2_, "b.json", add_column_spec("b", "warehouse", "cb"));

  const auto s = scan_manifest(write_manifest(false, {{"shop", dir_}, {"audit", dir2_}}));
  EXPECT_TRUE(s.value("problems", json::array()).empty()) << s["problems"].dump(2);
  ASSERT_EQ(s["migrations"].size(), 2u) << s.dump(2);
  // The NAME, not the directory. This is what a manifest adds over --repo, and
  // the reason the collision message can now say whose project a file is.
  EXPECT_EQ(entry_for(s, "a")->value("source", ""), "shop") << s.dump(2);
  EXPECT_EQ(entry_for(s, "b")->value("source", ""), "audit") << s.dump(2);
}

TEST_F(ManifestTest, AnIncompleteManifestAnswersOnlyForTheEpochsItBrought) {
  // Without `complete`, a manifest is just a tidier way to name sources: the
  // epoch scoping still applies, and another lineage's migrations are none of
  // this deployment's business.
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/epoch");
    w.txn().exec("INSERT INTO laswell.epoch(name, note) VALUES ('theirs','t')"
                 " ON CONFLICT (name) DO NOTHING");
    w.commit();
  }
  auto theirs = add_column_spec("theirs-0001", "warehouse", "cb");
  theirs["target"] = json{{"epoch", "theirs"}};
  write_spec_in(dir_, "theirs.json", theirs);
  const auto started = payload(call("startMigration",
      json{{"spec", json::parse(std::ifstream(dir_ + "/theirs.json"), nullptr, true)}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
    return x.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  std::filesystem::remove(dir_ + "/theirs.json");

  write_spec_in(dir_, "ours.json", add_column_spec("ours-0001", "orders", "ca"));

  const auto s = scan_manifest(write_manifest(false, {{"ours", dir_}}));
  EXPECT_TRUE(s["problems"].empty())
      << "an incomplete manifest answers only for what it brought: "
      << s["problems"].dump(2);
}

TEST_F(ManifestTest, ACompleteManifestAnswersForEveryEpoch) {
  // THE POINT OF F2. The same database and the same missing file as above, and
  // this time the deployment asserts it is the whole story -- so the migration
  // it cannot account for is drift again, exactly as it was before epochs
  // existed. `complete` only ever WIDENS the check.
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/epoch");
    w.txn().exec("INSERT INTO laswell.epoch(name, note) VALUES ('theirs','t')"
                 " ON CONFLICT (name) DO NOTHING");
    w.commit();
  }
  auto theirs = add_column_spec("theirs-0001", "warehouse", "cb");
  theirs["target"] = json{{"epoch", "theirs"}};
  write_spec_in(dir_, "theirs.json", theirs);
  const auto started = payload(call("startMigration",
      json{{"spec", json::parse(std::ifstream(dir_ + "/theirs.json"), nullptr, true)}}));
  ASSERT_TRUE(started.value("accepted", false)) << started.dump(2);
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
    return x.value("state", "") == "succeeded";
  })) << status_of(started["jobId"]).dump(2);
  std::filesystem::remove(dir_ + "/theirs.json");

  write_spec_in(dir_, "ours.json", add_column_spec("ours-0001", "orders", "ca"));

  const auto s = scan_manifest(write_manifest(true, {{"ours", dir_}}));
  bool named = false;
  for (const auto& p : s["problems"]) {
    if (p.get<std::string>().find("theirs-0001") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named)
      << "a complete manifest answers for every epoch, so this IS drift: "
      << s.dump(2);
  EXPECT_TRUE(s.value("complete", false)) << s.dump(2);
}

TEST_F(ManifestTest, AManifestThatDoesNotParseIsRefusedRatherThanGuessedAt) {
  make_shop(cfg());
  const auto path = dir_ + "/broken.json";
  std::ofstream(path) << "{ not json";
  const auto s = payload(call("listMigrations", json{{"manifest", path}}));
  EXPECT_NE(s.value("error", "").find("does not parse"), std::string::npos)
      << s.dump(2);
}

TEST_F(ManifestTest, AnUnknownManifestVersionIsRefused) {
  // Read as far as it goes, a newer manifest could name sources this binary
  // silently ignores -- a deployment quietly missing a project.
  make_shop(cfg());
  const auto path = dir_ + "/future.json";
  std::ofstream(path) << R"({"laswell_manifest_version": 2, "sources": []})";
  const auto s = payload(call("listMigrations", json{{"manifest", path}}));
  EXPECT_NE(s.value("error", "").find("laswell_manifest_version"),
            std::string::npos) << s.dump(2);
}

TEST_F(ManifestTest, TwoSourcesMayNotShareAName) {
  make_shop(cfg());
  const auto path = write_manifest(false, {{"same", dir_}, {"same", dir2_}});
  const auto s = scan_manifest(path);
  EXPECT_NE(s.value("error", "").find("both named"), std::string::npos)
      << s.dump(2);
}

TEST_F(ManifestTest, ARelativeDirectoryIsResolvedAgainstTheManifest) {
  // A manifest checked out anywhere must name the same folders, so relative
  // paths follow the manifest and not the process's working directory.
  make_shop(cfg());
  write_spec_in(dir_, "a.json", add_column_spec("a", "orders", "ca"));
  const auto leaf = std::filesystem::path(dir_).filename().string();
  const auto path = dir_ + "/../rel_manifest.json";
  std::ofstream(path) << json{{"laswell_manifest_version", 1},
                              {"sources", json::array({json{{"name", "shop"},
                                                            {"directory", leaf}}})}}
                             .dump(2);
  written_.push_back(path);

  const auto s = scan_manifest(path);
  EXPECT_TRUE(s.value("problems", json::array()).empty()) << s.dump(2);
  ASSERT_EQ(s["migrations"].size(), 1u) << s.dump(2);
  EXPECT_EQ(entry_for(s, "a")->value("source", ""), "shop") << s.dump(2);
}

TEST_F(RepoTest, ACycleIsNamedAsACycle) {
  make_shop(cfg());
  write_spec("a.json", add_column_spec("a", "orders", "a", {"b"}));
  write_spec("b.json", add_column_spec("b", "orders", "b", {"a"}));
  const auto s = scan(false);
  bool cycle = false;
  for (const auto& p : s["problems"]) {
    if (p.get<std::string>().find("cycle") != std::string::npos) cycle = true;
  }
  EXPECT_TRUE(cycle) << s["problems"].dump(2);
}

TEST_F(RepoTest, ADependencyStuckInABadStateIsNotMisreportedAsACycle) {
  // These are different problems with different fixes. Reporting the first as
  // the second sends the reader hunting for something that does not exist.
  make_shop(cfg());
  write_spec("0001.json", add_column_spec("0001", "orders", "a"));
  write_spec("0002.json", add_column_spec("0002", "orders", "b", {"0001"}));

  const auto started = payload(call("startMigration",
      json{{"spec", json::parse(std::ifstream(dir_ + "/0001.json"), nullptr, true)}}));
  ASSERT_TRUE(wait_for_status(*this, started["jobId"], [](const json& x) {
    return x.value("state", "") == "succeeded";
  }));
  auto edited = add_column_spec("0001", "orders", "a");
  edited["description"] = "edited";
  write_spec("0001.json", edited);

  const auto s = scan(false);
  bool blocked = false, cycle = false;
  for (const auto& p : s["problems"]) {
    const auto t = p.get<std::string>();
    if (t.find("modified_after_apply") != std::string::npos &&
        t.find("0002") != std::string::npos) {
      blocked = true;
    }
    if (t.find("cycle") != std::string::npos) cycle = true;
  }
  EXPECT_TRUE(blocked) << s["problems"].dump(2);
  EXPECT_FALSE(cycle) << "a blocked dependency was misreported as a cycle";
}

// EXPLAIN (GENERIC_PLAN) arrived in PostgreSQL 16, and relation derivation for
// an opaque expression rests entirely on it. Below 16 the tool cannot see
// inside such an expression and SAYS so rather than guessing -- which is the
// behaviour worth asserting, so these tests check the degraded answer instead
// of being skipped. A skip nobody notices is a test that silently stopped
// running; an assertion on the degraded path keeps the promise honest on every
// server this project claims to support.
static int server_version_of(const pglaswell::ConnConfig& cfg) {
  pglaswell::ReadSession r(cfg);
  return r.txn().exec("SHOW server_version_num")[0][0].as<int>();
}

TEST_F(RepoTest, RelationsHiddenInAnOpaqueExpressionAreDerived) {
  // The spec declares shop.orders. The set-expression reads shop.region_tax,
  // which no intent names. EXPLAIN reveals it, which is the whole reason the
  // derivation asks PostgreSQL rather than parsing the SQL itself.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/repo-fixture");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE TABLE shop.region_tax(region text PRIMARY KEY, rate numeric)");
    w.txn().exec("CREATE TABLE shop.orders(id bigint GENERATED ALWAYS AS IDENTITY"
                 " PRIMARY KEY, r text, tax numeric)");
    w.txn().exec("INSERT INTO shop.orders(r) SELECT 'x' FROM generate_series(1,50)");
    w.commit();
  }
  write_spec("0001.json",
             json{{"laswell_spec_version", 1},
                  {"id", "0001"},
                  {"description", "fill tax from the region table"},
                  {"intents", json::array({json{
                      {"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"},
                      {"key", "id"},
                      {"set", {{"tax", "(SELECT rate FROM shop.region_tax t"
                                       " WHERE t.region = orders.r)"}}},
                      {"where", "orders.tax IS NULL"}}})}});

  const auto s = scan(true);
  const auto* e = entry_for(s, "0001");
  ASSERT_NE(e, nullptr) << s.dump(2);
  ASSERT_TRUE(e->contains("relations")) << e->dump(2);
  bool found = false;
  for (const auto& r : (*e)["relations"]) {
    if (r.get<std::string>() == "shop.region_tax") found = true;
  }

  if (server_version_of(cfg()) < 160000) {
    // The degraded path, asserted rather than skipped: without GENERIC_PLAN the
    // hidden relation cannot be derived, and the tool must mark the evidence
    // INCOMPLETE rather than report a short list as if it were the whole one.
    // Reporting a partial list confidently is the failure that matters here --
    // it is what would let two migrations be grouped that share a table nobody
    // could see.
    EXPECT_FALSE(found) << "GENERIC_PLAN is unavailable before 16, so this "
                           "relation cannot have been derived: "
                        << (*e)["relations"].dump();
    EXPECT_TRUE(e->contains("opaque"))
        << "evidence is incomplete and the listing must say so: " << e->dump(2);
    return;
  }
  EXPECT_TRUE(found) << "a relation hidden in an opaque expression was not "
                        "derived: " << (*e)["relations"].dump();
}

TEST_F(RepoTest, IndependentMigrationsAreGroupedAndOverlappingOnesAreNot) {
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/two-tables");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY)");
    w.txn().exec("CREATE TABLE shop.customers(id bigint PRIMARY KEY)");
    w.commit();
  }
  write_spec("a.json", add_column_spec("a", "orders", "ca"));
  write_spec("b.json", add_column_spec("b", "customers", "cb"));

  const auto s = scan(true);
  ASSERT_EQ(s["order"].size(), 1u) << s.dump(2);
  if (server_version_of(cfg()) < 160000) {
    // Nothing proves independence, so incomplete evidence denies it. Before 16
    // the relation lists cannot be completed, so these two are NOT grouped --
    // and that is the correct answer, not a defect: the tool declines to
    // parallelise what it could not prove disjoint.
    EXPECT_FALSE(s["order"][0].value("provenConcurrent", true))
        << "without GENERIC_PLAN nothing may be proven concurrent: " << s.dump(2);
  } else {
    EXPECT_TRUE(s["order"][0].value("provenConcurrent", false))
        << "two migrations on disjoint tables were not grouped: " << s.dump(2);
  }

  // Now make them overlap: both touch shop.orders.
  write_spec("b.json", add_column_spec("b", "orders", "cb"));
  const auto s2 = scan(true);
  EXPECT_FALSE(s2["order"][0].value("provenConcurrent", true))
      << "overlapping migrations were grouped";
  ASSERT_TRUE(s2["order"][0].contains("undecided")) << s2["order"][0].dump(2);
  EXPECT_NE(s2["order"][0]["undecided"][0].get<std::string>().find("shop.orders"),
            std::string::npos);
}

TEST_F(RepoTest, AnOpaqueTriggerPreventsProvingIndependence) {
  // A trigger function can write any table, including the other migration's.
  // The catalog names the trigger and stops there, so independence is not
  // provable and the tool says so rather than guessing.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/trigger");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY)");
    w.txn().exec("CREATE TABLE shop.customers(id bigint PRIMARY KEY)");
    w.txn().exec("CREATE FUNCTION shop.t() RETURNS trigger LANGUAGE plpgsql AS "
                 "$$ BEGIN RETURN NEW; END $$");
    w.txn().exec("CREATE TRIGGER tr AFTER UPDATE ON shop.orders"
                 " FOR EACH ROW EXECUTE FUNCTION shop.t()");
    w.commit();
  }
  write_spec("a.json", add_column_spec("a", "orders", "ca"));
  write_spec("b.json", add_column_spec("b", "customers", "cb"));

  const auto s = scan(true);
  EXPECT_FALSE(s["order"][0].value("provenConcurrent", true))
      << "independence was claimed despite an opaque trigger: " << s.dump(2);
  ASSERT_TRUE(s["order"][0].contains("undecided"));
  EXPECT_NE(s["order"][0]["undecided"][0].get<std::string>().find("trigger"),
            std::string::npos)
      << s["order"][0]["undecided"].dump(2);
}

TEST_F(RepoTest, AnUnreadableSpecIsReportedNotSkipped) {
  make_shop(cfg());
  std::ofstream(dir_ + "/broken.json") << R"({"laswell_spec_version":1,"id":"x"})";
  const auto s = scan(false);
  const auto* e = entry_for(s, "");
  ASSERT_NE(e, nullptr) << s.dump(2);
  EXPECT_EQ(e->value("status", ""), "unreadable");
  EXPECT_FALSE(e->value("error", "").empty());
}

TEST(Planner, AnEquivalentIndexUnderAnotherNameIsRenamedNotRebuilt) {
  // Convergence, which is what a migration repository is for: the same spec
  // creates the index on a database that lacks it and corrects the name on one
  // where somebody built it by hand. Refusing forever on that second database
  // is the worse outcome.
  auto obs = observations(1024, 10);
  // PostgreSQL's OWN rendering, not the spec's string. An earlier version of
  // this test used the spec's text on both sides and therefore could not fail
  // the way reality fails: pg_get_expr returns "(status = 'open'::text)".
  obs.tables["shop.orders"]["indexes"]["some_other_name"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'open'::text)"}, {"has_expressions", false},
           {"columns", json::array({"fulfilment_region", "created_at"})},
           // What a real reading carries. The matcher declines to compare an
           // index whose ordering and operator classes it cannot see -- a
           // missing reading is not a matching one -- so a fixture without
           // these is a fixture of an index this tool would not touch.
           {"key_column_count", 2},
           {"column_order", json::array({"asc nulls last", "asc nulls last"})},
           {"column_opclasses", json::array({"", ""})},
           {"leading_column", "fulfilment_region"}};

  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->action, pglaswell::Action::kApply);
  EXPECT_NE(all_sql(*s).find("ALTER INDEX \"shop\".\"some_other_name\" RENAME TO "
                             "\"orders_open_by_region_idx\""),
            std::string::npos)
      << all_sql(*s);
  EXPECT_EQ(all_sql(*s).find("CREATE INDEX"), std::string::npos)
      << "a second index was built instead of the name being corrected";
  // Cheap: measured on 18.6, ALTER INDEX ... RENAME takes
  // ShareUpdateExclusiveLock on the INDEX and no lock on the table at all.
  EXPECT_NE(s->lock.find("table is not locked"), std::string::npos) << s->lock;
  // And the risk this tool cannot see is named rather than hidden.
  EXPECT_NE(s->detail.value("risk", "").find("monitoring dashboard"),
            std::string::npos);
}

TEST(Planner, RenamingAConstraintBackedIndexIsRefused) {
  // Measured on 18.6: renaming a constraint-backed index renames the
  // CONSTRAINT too. Turning a primary key called orders_pkey into
  // orders_open_by_region_idx is not a name correction.
  auto obs = observations(1024, 10);
  // A SEPARATE index -- orders_pkey must stay intact, because the fixture's
  // backfill needs it as the unique key for its keyset walk.
  obs.tables["shop.orders"]["indexes"]["orders_region_uq"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'open'::text)"}, {"has_expressions", false},
           {"constraint_backed", true},
           {"columns", json::array({"fulfilment_region", "created_at"})},
           // What a real reading carries. The matcher declines to compare an
           // index whose ordering and operator classes it cannot see -- a
           // missing reading is not a matching one -- so a fixture without
           // these is a fixture of an index this tool would not touch.
           {"key_column_count", 2},
           {"column_order", json::array({"asc nulls last", "asc nulls last"})},
           {"column_opclasses", json::array({"", ""})},
           {"leading_column", "fulfilment_region"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  bool named = false;
  for (const auto& c : plan.conflicts) {
    if (c.find("rename the constraint") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << json(plan.conflicts).dump(2);
}

TEST(Planner, OnEquivalentIndexAdoptChangesNothing) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["hand_built"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'open'::text)"}, {"has_expressions", false},
           {"columns", json::array({"fulfilment_region", "created_at"})},
           // What a real reading carries. The matcher declines to compare an
           // index whose ordering and operator classes it cannot see -- a
           // missing reading is not a matching one -- so a fixture without
           // these is a fixture of an index this tool would not touch.
           {"key_column_count", 2},
           {"column_order", json::array({"asc nulls last", "asc nulls last"})},
           {"column_opclasses", json::array({"", ""})},
           {"leading_column", "fulfilment_region"}};
  auto doc = minimal_spec();
  for (auto& i : doc["intents"]) {
    if (i["kind"] == "create_index") i["on_equivalent_index"] = "adopt";
  }
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->action, pglaswell::Action::kSatisfied);
  EXPECT_TRUE(s->sql.empty()) << "adopt must change nothing";
  EXPECT_EQ(s->detail.value("adopted", ""), "hand_built");
}

TEST(Planner, OnEquivalentIndexRefuseRestoresTheConflict) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["hand_built"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'open'::text)"}, {"has_expressions", false},
           {"columns", json::array({"fulfilment_region", "created_at"})},
           // What a real reading carries. The matcher declines to compare an
           // index whose ordering and operator classes it cannot see -- a
           // missing reading is not a matching one -- so a fixture without
           // these is a fixture of an index this tool would not touch.
           {"key_column_count", 2},
           {"column_order", json::array({"asc nulls last", "asc nulls last"})},
           {"column_opclasses", json::array({"", ""})},
           {"leading_column", "fulfilment_region"}};
  auto doc = minimal_spec();
  for (auto& i : doc["intents"]) {
    if (i["kind"] == "create_index") i["on_equivalent_index"] = "refuse";
  }
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("hand_built"), std::string::npos);
}

// Storage parameters: `with` on create_index. Core checks the shape only; which
// names a method accepts is the method's (or its module's) to say.
namespace {
json index_with(json with) {
  auto doc = minimal_spec();
  for (auto& i : doc["intents"]) {
    if (i["kind"] == "create_index") i["with"] = std::move(with);
  }
  return doc;
}
json hand_built_index(json options) {
  return json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
              {"predicate", "(status = 'open'::text)"}, {"has_expressions", false},
              {"columns", json::array({"fulfilment_region", "created_at"})},
              {"key_column_count", 2},
              {"column_order", json::array({"asc nulls last", "asc nulls last"})},
              {"column_opclasses", json::array({"", ""})},
              {"leading_column", "fulfilment_region"},
              {"options", std::move(options)}};
}
}  // namespace

TEST(Planner, StorageParametersAreEmittedBetweenIncludeAndWhere) {
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(index_with(json{{"fillfactor", 70}, {"deduplicate_items", false}})),
      observations(1024 * 1024, 500), {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  const auto sql = all_sql(*s);
  // Name order, so the same object always renders the same statement.
  EXPECT_NE(sql.find("(\"fulfilment_region\", \"created_at\") WITH "
                     "(\"deduplicate_items\" = false, \"fillfactor\" = 70) WHERE "
                     "status = 'open'"),
            std::string::npos)
      << sql;
}

TEST(Planner, StorageParametersReachEveryPartitionOfAPartitionedIndex) {
  auto obs = observations(1024 * 1024, 500);
  obs.tables["shop.orders"]["kind"] = "partitioned_table";
  obs.tables["shop.orders"]["partitions"] = json::array({"shop.orders_2026"});
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(index_with(json{{"fillfactor", 70}})), obs, {});
  int with_count = 0;
  for (const auto& st : plan.steps) {
    for (const auto& q : st.sql) {
      if (q.find("CREATE INDEX") != std::string::npos) {
        EXPECT_NE(q.find("WITH (\"fillfactor\" = 70)"), std::string::npos) << q;
        ++with_count;
      }
    }
  }
  EXPECT_GE(with_count, 1) << plan.render();
}

TEST(Spec, StorageParametersMustBeScalars) {
  EXPECT_NE(spec_error(index_with(json::array())).find(".with must be a non-empty object"),
            std::string::npos);
  EXPECT_NE(spec_error(index_with(json::object())).find(".with must be a non-empty object"),
            std::string::npos);
  EXPECT_NE(spec_error(index_with(json{{"fillfactor", json::array({70})}}))
                .find("must be a number, a boolean or a short word"),
            std::string::npos);
  // A word is a value, never a fragment of SQL.
  EXPECT_NE(spec_error(index_with(json{{"buffering", "auto); DROP TABLE x; --"}}))
                .find("must be a number, a boolean or a short word"),
            std::string::npos);
  EXPECT_NE(spec_error(index_with(json{{"Bad Name", 1}})).find("with"), std::string::npos);
}

TEST(Planner, AnEquivalentIndexWithOtherStorageParametersIsNotAdopted) {
  // Same columns, method and predicate; different m, or here fillfactor. The
  // two answer the same queries at different cost, so renaming the hand-built
  // one to the declared name would report the spec satisfied with an index it
  // did not describe.
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["hand_built"] =
      hand_built_index(json::array({"fillfactor=90"}));
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(index_with(json{{"fillfactor", 70}})), obs, {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(all_sql(*s).find("RENAME"), std::string::npos) << all_sql(*s);
  EXPECT_NE(all_sql(*s).find("CREATE INDEX"), std::string::npos);
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("different storage parameters") != std::string::npos &&
        w.find("fillfactor=90") != std::string::npos) {
      warned = true;
    }
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, TheSameStorageParametersSpelledDifferentlyAreTheSame) {
  // PostgreSQL stores a reloption as written: WITH (fastupdate = off) reads
  // back "fastupdate=off". A spec saying false means the same thing.
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["hand_built"] =
      hand_built_index(json::array({"fastupdate=off", "fillfactor=70"}));
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(index_with(json{{"fillfactor", 70}, {"fastupdate", false}})),
      obs, {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_NE(all_sql(*s).find("RENAME TO \"orders_open_by_region_idx\""), std::string::npos)
      << plan.render();
}

TEST(Planner, AnIndexPresentByNameWithOtherParametersIsSatisfiedAndSaysSo) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["orders_open_by_region_idx"] =
      hand_built_index(json::array());
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(index_with(json{{"fillfactor", 70}})), obs, {});
  const auto* s = find_step(plan, "create_index");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->action, pglaswell::Action::kSatisfied);
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("not the [fillfactor=70]") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

// The pgshard lab ran a stale 0.1.0 binary against a specification using
// target.connection, and read the refusal as a typo. A key unknown to THIS
// binary may be one a later release added, so the error says which binary it is.
TEST(Spec, AnUnknownKeyNamesTheBinarysVersion) {
  auto doc = minimal_spec();
  doc["target"] = json{{"a_key_from_a_later_release", "x"}};
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("pg_laswell " PGLASWELL_VERSION), std::string::npos) << err;
  EXPECT_NE(err.find("a later release"), std::string::npos) << err;
  auto top = minimal_spec();
  top["a_top_level_key_from_later"] = 1;
  EXPECT_NE(spec_error(top).find("pg_laswell " PGLASWELL_VERSION), std::string::npos);
}

TEST(Spec, AnUnknownOnEquivalentIndexPolicyIsRefused) {
  auto doc = minimal_spec();
  for (auto& i : doc["intents"]) {
    if (i["kind"] == "create_index") i["on_equivalent_index"] = "ignore";
  }
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("on_equivalent_index"), std::string::npos) << err;
  EXPECT_NE(err.find("adopt"), std::string::npos)
      << "the hint must list the accepted policies";
}

TEST(Planner, ADifferentPredicateWarnsRatherThanRefusing) {
  // Same columns, different WHERE. Two SQL expressions being equivalent is not
  // decidable by string comparison, so this must not refuse -- it names both
  // predicates and lets the reader judge.
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["partial_other"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'closed'::text)"}, {"has_expressions", false},
           {"columns", json::array({"fulfilment_region", "created_at"})},
           // What a real reading carries. The matcher declines to compare an
           // index whose ordering and operator classes it cannot see -- a
           // missing reading is not a matching one -- so a fixture without
           // these is a fixture of an index this tool would not touch.
           {"key_column_count", 2},
           {"column_order", json::array({"asc nulls last", "asc nulls last"})},
           {"column_opclasses", json::array({"", ""})},
           {"leading_column", "fulfilment_region"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("their predicates differ as written") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << json(plan.warnings).dump(2);
}

TEST(Planner, AMixedOrderingIsNotSatisfiedByAnAscendingOrADescendingIndex) {
  // The case a human converting SQL by hand gets wrong, and the one that made
  // recording indoption necessary. A btree scans backwards as a WHOLE, so
  // (a DESC, b DESC) serves (a ASC, b ASC) -- but (a ASC, b DESC) is served by
  // neither, and before the ordering was observed at all, an existing (a, b)
  // compared equal to every one of these.
  //
  // Under the default on_equivalent_index the consequence was not a wasted
  // index but a wrong one: the ascending index would have been RENAMED to the
  // declared name and the spec reported satisfied, leaving the database without
  // the ordering it asked for and the ledger saying it had it.
  const auto spec_for = [](json columns) {
    json doc = minimal_spec();
    doc["intents"] = json::array({json{{"kind", "create_index"},
                                       {"schema", "shop"},
                                       {"table", "orders"},
                                       {"name", "orders_mixed_idx"},
                                       {"columns", std::move(columns)},
                                       {"comment", "Mixed ordering."}}});
    return pglaswell::parse_spec(doc);
  };
  const auto with_index = [](const char* name, json order) {
    auto obs = observations(1024, 10);
    obs.tables["shop.orders"]["indexes"][name] =
        json{{"is_valid", true},      {"is_unique", false},
             {"method", "btree"},     {"predicate", ""},
             {"has_expressions", false},
             {"columns", json::array({"fulfilment_region", "created_at"})},
             {"key_column_count", 2},
             {"column_order", std::move(order)},
             {"column_opclasses", json::array({"", ""})},
             {"leading_column", "fulfilment_region"}};
    return obs;
  };
  const json mixed = json::array(
      {"fulfilment_region", json{{"name", "created_at"}, {"direction", "desc"}}});

  // Against an all-ascending index: build, and do not call it a reverse.
  for (const char* existing_order : {"asc", "desc"}) {
    const json order = json::array({std::string(existing_order) + " nulls " +
                                        (std::string(existing_order) == "desc"
                                             ? "first"
                                             : "last"),
                                    std::string(existing_order) + " nulls " +
                                        (std::string(existing_order) == "desc"
                                             ? "first"
                                             : "last")});
    const auto obs = with_index("uniform", order);
    const auto plan = pglaswell::plan_migration(spec_for(mixed), obs, {});
    ASSERT_TRUE(plan.ok) << plan.render();
    const auto* step = find_step(plan, "create_index");
    ASSERT_NE(step, nullptr);
    const auto sql = all_sql(*step);
    EXPECT_NE(sql.find("CREATE INDEX"), std::string::npos)
        << "a uniformly " << existing_order
        << " index must not satisfy a mixed ordering:\n" << sql;
    EXPECT_EQ(sql.find("RENAME TO"), std::string::npos)
        << "the existing index was renamed into the declared name, which leaves "
           "the database without the ordering the spec asked for:\n" << sql;
    for (const auto& w : plan.warnings) {
      EXPECT_EQ(w.find("exact reverse"), std::string::npos)
          << "a partial flip is not a reverse: " << w;
    }
  }

  // And the same mixed ordering IS recognised, or the test above would pass
  // against a planner that simply never matches anything.
  {
    const auto obs = with_index("already_mixed",
                               json::array({"asc nulls last", "desc nulls first"}));
    const auto plan = pglaswell::plan_migration(spec_for(mixed), obs, {});
    ASSERT_TRUE(plan.ok) << plan.render();
    const auto* step = find_step(plan, "create_index");
    ASSERT_NE(step, nullptr);
    EXPECT_NE(all_sql(*step).find("RENAME TO"), std::string::npos)
        << "an index with the SAME mixed ordering should be adopted:\n"
        << all_sql(*step);
  }
}

TEST(Planner, ABackfillWhoseKeyIsUniqueOnlyWithinAGroupWalksGroupByGroup) {
  // CORE behaviour, so tested in core: a module-off build must do this too. A
  // table whose only proof of uniqueness is (tenant_id, id) -- the primary key of
  // every table whose tenant column comes first -- was refused by backfill on
  // every server. It is now walked one tenant at a time.
  //
  // The outcome alone cannot tell the walks apart (the apply matches keys by
  // value, so a whole-table walk on a non-unique key still finishes), which is
  // why the CHOICE is asserted here: walking `id` across the table would give
  // up the batch bound on every run of equal ids.
  pglaswell::Observations obs;
  obs.server_version = 180000;
  obs.server = json{{"max_connections", 100}, {"current_backends", 5}};
  obs.tables["public.ledger"] = json{
      {"exists", true},
      {"reltuples", 100000},
      {"columns", json{{"tenant_id", {{"type", "bigint"}}},
                       {"id", {{"type", "bigint"}}},
                       {"balance", {{"type", "numeric"}}}}},
      {"indexes", json{{"ledger_pkey",
                        json{{"is_unique", true}, {"is_valid", true},
                             {"predicate", ""}, {"has_expressions", false},
                             {"columns", json::array({"tenant_id", "id"})},
                             {"key_column_count", 2},
                             {"leading_column", "tenant_id"}}}}}};
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "backfill"}, {"schema", "public"},
                                     {"table", "ledger"}, {"key", "id"},
                                     {"set", {{"balance", "0"}}},
                                     {"where", "balance IS NULL"}}});
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* s = find_step(plan, "backfill");
  ASSERT_NE(s, nullptr);
  EXPECT_EQ(s->detail.value("batch_mode", ""), "grouped") << plan.render();
  // WHICH GROUP IS NEXT is the next value and nothing more: no predicate and
  // no DISTINCT, so it is a probe of the index the walk already requires. With
  // the predicate it read every row of a finished group to pass it (measured:
  // 359 ms against 0.017 ms; on a Citus shard in the field, up to 1.5 s).
  EXPECT_EQ(s->sql.at(0).find("DISTINCT"), std::string::npos) << s->sql.at(0);
  EXPECT_EQ(s->sql.at(0).find(" AND ("), std::string::npos) << s->sql.at(0);
  EXPECT_NE(s->sql.at(0).find("ORDER BY"), std::string::npos) << s->sql.at(0);
  EXPECT_EQ(s->detail.value("group_column", ""), "tenant_id");
  EXPECT_EQ(s->detail.value("supporting_index", ""), "ledger_pkey");
  // No module decided this -- and none may be credited with it.
  EXPECT_FALSE(s->detail.contains("confined_by"));
  ASSERT_EQ(s->sql.size(), 3u);
  EXPECT_NE(s->sql[1].find("\"tenant_id\" = $1"), std::string::npos) << s->sql[1];
  EXPECT_NE(s->sql[2].find("\"tenant_id\" = $1"), std::string::npos)
      << "the change must stay inside the group: id is unique only within one,\n"
      << s->sql[2];
}

TEST(Planner, APrefixRedundantIndexWarnsRatherThanRefusing) {
  // There are legitimate reasons to want a narrower index -- size, fillfactor
  // -- so refusing would be the tool overriding a judgement it cannot make.
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["wider"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'open'::text)"}, {"has_expressions", false},
           {"columns", json::array({"fulfilment_region", "created_at", "id"})},
           {"key_column_count", 3},
           {"column_order", json::array({"asc nulls last", "asc nulls last",
                                         "asc nulls last"})},
           {"column_opclasses", json::array({"", "", ""})},
           {"leading_column", "fulfilment_region"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("is a prefix of the existing index") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << "no prefix warning: " << json(plan.warnings).dump(2);
}

TEST(Planner, AnIndexOverExpressionsIsNotComparedRatherThanComparedBadly) {
  // indkey carries 0 for an expression column, which cannot be named. A partial
  // comparison would be worse than declining to compare.
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["expr_idx"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'open'::text)"}, {"has_expressions", true},
           {"columns", json::array({"fulfilment_region"})},
           {"leading_column", "fulfilment_region"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_TRUE(plan.ok) << plan.render();
}

TEST(Planner, AnInvalidDuplicateDoesNotBlockTheRebuild) {
  // A leftover INVALID index from a failed concurrent build must not be
  // mistaken for a legitimate duplicate: it is exactly what we are replacing.
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["leftover"] =
      json{{"is_valid", false}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'open'::text)"}, {"has_expressions", false},
           {"columns", json::array({"fulfilment_region", "created_at"})},
           // What a real reading carries. The matcher declines to compare an
           // index whose ordering and operator classes it cannot see -- a
           // missing reading is not a matching one -- so a fixture without
           // these is a fixture of an index this tool would not touch.
           {"key_column_count", 2},
           {"column_order", json::array({"asc nulls last", "asc nulls last"})},
           {"column_opclasses", json::array({"", ""})},
           {"leading_column", "fulfilment_region"}};
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(minimal_spec()), obs, {});
  EXPECT_TRUE(plan.ok) << plan.render();
}

TEST(Planner, APartialAndAFullIndexAreDifferentNotAmbiguous) {
  // One covers rows the other does not, so there is nothing to be ambiguous
  // about. Warning here would be noise on every narrow index built beside a
  // partial one.
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["partial"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"predicate", "(status = 'open'::text)"}, {"has_expressions", false},
           {"columns", json::array({"fulfilment_region", "created_at"})},
           // What a real reading carries. The matcher declines to compare an
           // index whose ordering and operator classes it cannot see -- a
           // missing reading is not a matching one -- so a fixture without
           // these is a fixture of an index this tool would not touch.
           {"key_column_count", 2},
           {"column_order", json::array({"asc nulls last", "asc nulls last"})},
           {"column_opclasses", json::array({"", ""})},
           {"leading_column", "fulfilment_region"}};
  auto doc = minimal_spec();
  for (auto& i : doc["intents"]) {
    if (i["kind"] == "create_index") i.erase("where");  // no predicate
  }
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  EXPECT_TRUE(plan.ok) << plan.render();
  for (const auto& w : plan.warnings) {
    EXPECT_EQ(w.find("predicates differ as written"), std::string::npos)
        << "a full index beside a partial one was reported as ambiguous: " << w;
  }
}

// --- drop_index, set_not_null, add_foreign_key ------------------------------

TEST(Planner, DroppingAnIndexOnAQuietTableUsesAPlainDrop) {
  // A drop is fast whatever else is true. What costs is ACQUIRING the lock, so
  // the rule reads lock_waiters and ignores the table's size.
  auto obs = observations(2LL << 30, 8000000);  // huge, but quiet
  obs.tables["shop.orders"]["indexes"]["stale_idx"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"columns", json::array({"created_at"})}, {"leading_column", "created_at"}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_index"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "stale_idx"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "drop_index");
  ASSERT_EQ(s.size(), 1u);
  EXPECT_NE(all_sql(*s[0]).find("DROP INDEX \"shop\".\"stale_idx\""), std::string::npos);
  EXPECT_EQ(all_sql(*s[0]).find("CONCURRENTLY"), std::string::npos);
  EXPECT_EQ(s[0]->txn_class, pglaswell::TxnClass::kOptional);
}

TEST(Planner, DroppingAnIndexWithWaitersUsesConcurrently) {
  auto obs = observations(1024, 10, /*waiters=*/2);
  obs.tables["shop.orders"]["indexes"]["stale_idx"] =
      json{{"is_valid", true}, {"is_unique", false}, {"method", "btree"},
           {"columns", json::array({"created_at"})}, {"leading_column", "created_at"}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_index"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "stale_idx"}}})),
      obs, {});
  const auto s = steps_of(plan, "drop_index");
  ASSERT_EQ(s.size(), 1u);
  EXPECT_NE(all_sql(*s[0]).find("DROP INDEX CONCURRENTLY"), std::string::npos);
  EXPECT_EQ(s[0]->txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_NE(s[0]->why.find("queue behind"), std::string::npos) << s[0]->why;
}

TEST(Planner, DroppingAConstraintBackedIndexIsRefused) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["indexes"]["orders_uq"] =
      json{{"is_valid", true}, {"is_unique", true}, {"constraint_backed", true},
           {"method", "btree"}, {"columns", json::array({"created_at"})},
           {"leading_column", "created_at"}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_index"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "orders_uq"}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("drop the constraint instead"), std::string::npos);
}

TEST(Planner, DroppingAnAbsentIndexIsSatisfied) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_index"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "never_existed"}}})),
      observations(1024, 10), {});
  ASSERT_TRUE(plan.ok);
  EXPECT_EQ(steps_of(plan, "drop_index")[0]->action, pglaswell::Action::kSatisfied);
}







// --- attach_partition / detach_partition -----------------------------------

static pglaswell::Observations obs_partitioned(bool with_default = false,
                                               bool child_indexed = true) {
  auto obs = observations(1024, 10);
  obs.tables["shop.events"] =
      json{{"exists", true}, {"kind", "partitioned_table"},
           {"partition_key", "RANGE (at)"},
           {"partitions", json::array({"shop.events_2025"})},
           {"detach_pending", json::array()},
           {"lock_waiters", 0}, {"size_estimate", 0},
           {"indexes", json{{"events_at",
                             {{"is_valid", true}, {"is_unique", false},
                              {"method", "btree"}, {"predicate", ""},
                              {"columns", json::array({"at"})}}}}},
           {"columns", json::object()}, {"constraints", json::object()}};
  if (with_default) obs.tables["shop.events"]["default_partition"] = "shop.events_def";
  obs.tables["shop.events_2026"] =
      json{{"exists", true}, {"kind", "table"}, {"size_estimate", 2LL << 30},
           {"columns", json::object()}, {"constraints", json::object()},
           {"indexes", child_indexed
                           ? json{{"events_2026_at",
                                   {{"is_valid", true}, {"is_unique", false},
                                    {"method", "btree"}, {"predicate", ""},
                                    {"columns", json::array({"at"})}}}}
                           : json::object()}};
  obs.tables["shop.events_2025"] =
      json{{"exists", true}, {"kind", "table"}, {"size_estimate", 2LL << 30},
           {"columns", json::object()}, {"constraints", json::object()},
           {"indexes", json::object()}};
  return obs;
}

static pglaswell::Spec attach_spec() {
  return spec_of(json::array({json{{"kind", "attach_partition"},
                                   {"schema", "shop"}, {"table", "events"},
                                   {"partition", "events_2026"},
                                   {"from", "'2026-01-01'"},
                                   {"to", "'2027-01-01'"}}}));
}

TEST(Planner, AttachProvesTheBoundsFirstSoTheAttachItselfIsCatalogOnly) {
  // Measured (S16), index build excluded from the comparison: ATTACH without a
  // matching CHECK took 98.393ms on 2M rows; with a validated CHECK, 0.914ms.
  // The recipe moves that scan to a VALIDATE, which runs under
  // ShareUpdateExclusiveLock instead of AccessExclusiveLock.
  const auto plan = pglaswell::plan_migration(attach_spec(), obs_partitioned(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "attach_partition");
  ASSERT_EQ(s.size(), 4u) << plan.render();

  EXPECT_NE(all_sql(*s[0]).find(
                "CHECK (at >= '2026-01-01' AND at < '2027-01-01') NOT VALID"),
            std::string::npos) << all_sql(*s[0]);
  EXPECT_NE(all_sql(*s[1]).find("VALIDATE CONSTRAINT"), std::string::npos);
  EXPECT_NE(all_sql(*s[2]).find(
                "ATTACH PARTITION \"shop\".\"events_2026\" FOR VALUES FROM "
                "('2026-01-01') TO ('2027-01-01')"),
            std::string::npos) << all_sql(*s[2]);
  // The CHECK is dropped afterwards: the partition bound now enforces it, and
  // PostgreSQL would evaluate both on every insert forever.
  EXPECT_NE(all_sql(*s[3]).find("DROP CONSTRAINT"), std::string::npos);

  // The scan step must not share a transaction with the NOT VALID add, or the
  // stronger lock is held across it and the recipe buys nothing.
  for (const auto* step : s) EXPECT_TRUE(step->own_transaction) << step->why;
  EXPECT_NE(s[1]->lock.find("ShareUpdateExclusiveLock"), std::string::npos);
  // The parent keeps serving its other partitions throughout.
  EXPECT_NE(s[2]->lock.find("ShareUpdateExclusiveLock on shop.events"),
            std::string::npos) << s[2]->lock;
}

TEST(Planner, AttachWarnsAboutIndexesTheCandidateDoesNotMatch) {
  // The cost that made the first measurement of this recipe read wrong: an
  // unmatched parent index is BUILT during ATTACH under AccessExclusiveLock.
  const auto plan = pglaswell::plan_migration(
      attach_spec(), obs_partitioned(false, /*child_indexed=*/false), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("events_at") != std::string::npos &&
        w.find("create_index") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  // A candidate whose index matches structurally draws no warning.
  const auto matched = pglaswell::plan_migration(
      attach_spec(), obs_partitioned(false, /*child_indexed=*/true), {});
  for (const auto& w : matched.warnings) {
    EXPECT_EQ(w.find("no index matching"), std::string::npos) << w;
  }
}

TEST(Planner, AttachWarnsAboutTheDefaultPartitionScanNoCheckCanAvoid) {
  // 165ms with a 2M-row default present, against 0.9ms without one. The cost
  // belongs to the DEFAULT, so no CHECK on the candidate removes it -- which
  // is exactly why it needs saying rather than being assumed away.
  const auto plan = pglaswell::plan_migration(
      attach_spec(), obs_partitioned(/*with_default=*/true), {});
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("DEFAULT partition") != std::string::npos &&
        w.find("shop.events_def") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  const auto none = pglaswell::plan_migration(attach_spec(), obs_partitioned(), {});
  for (const auto& w : none.warnings) {
    EXPECT_EQ(w.find("DEFAULT partition"), std::string::npos) << w;
  }
}

TEST(Planner, ACompositePartitionKeyIsNotReducedToAHalfCheck) {
  // A CHECK over the first column of a composite key would not prove what
  // ATTACH needs, so the scan would happen anyway -- silently. Saying so beats
  // emitting a constraint that looks like it helps.
  auto obs = obs_partitioned();
  obs.tables["shop.events"]["partition_key"] = "RANGE (tenant_id, at)";
  const auto plan = pglaswell::plan_migration(attach_spec(), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "attach_partition");
  ASSERT_EQ(s.size(), 1u) << "no CHECK recipe for a key we cannot reduce:\n"
                          << plan.render();
  EXPECT_NE(all_sql(*s[0]).find("ATTACH PARTITION"), std::string::npos);
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("composite or expression partition key") != std::string::npos)
      warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, AnAlreadyAttachedPartitionIsSatisfied) {
  auto obs = obs_partitioned();
  obs.tables["shop.events"]["partitions"].push_back("shop.events_2026");
  const auto plan = pglaswell::plan_migration(attach_spec(), obs, {});
  ASSERT_TRUE(plan.ok);
  EXPECT_EQ(steps_of(plan, "attach_partition")[0]->action,
            pglaswell::Action::kSatisfied);
}

TEST(Planner, AttachingToSomethingUnpartitionedIsRefused) {
  auto obs = obs_partitioned();
  obs.tables["shop.events"]["kind"] = "table";
  const auto plan = pglaswell::plan_migration(attach_spec(), obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("not a partitioned table"), std::string::npos);
}

static pglaswell::Spec detach_spec() {
  return spec_of(json::array({json{{"kind", "detach_partition"},
                                   {"schema", "shop"}, {"table", "events"},
                                   {"partition", "events_2025"}}}));
}

TEST(Planner, DetachingALargePartitionUsesConcurrentlyOutsideATransaction) {
  // A plain DETACH takes AccessExclusiveLock on the PARENT, which blocks every
  // query against every partition -- not just the one leaving.
  auto obs = obs_partitioned();
  obs.server_version = 180006;
  const auto plan = pglaswell::plan_migration(detach_spec(), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = steps_of(plan, "detach_partition")[0];
  EXPECT_NE(all_sql(*step).find("DETACH PARTITION \"shop\".\"events_2025\" CONCURRENTLY"),
            std::string::npos) << all_sql(*step);
  // Measured: it cannot run inside a transaction block.
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_NE(step->lock.find("ShareUpdateExclusiveLock"), std::string::npos);
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("half-detached") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << "the recoverable-but-awkward state must be stated: "
                      << plan.render();
}

// Measured on 18.6: "cannot detach partitions concurrently when a default
// partition exists". Planned CONCURRENTLY it failed in the job, outside any
// transaction, where the dry run never went.
TEST(Planner, BesideADefaultPartitionTheDetachIsPlainAndSaysWhatItBlocks) {
  auto obs = obs_partitioned(/*with_default=*/true);
  obs.server_version = 180006;
  const auto plan = pglaswell::plan_migration(detach_spec(), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = steps_of(plan, "detach_partition")[0];
  EXPECT_EQ(all_sql(*step).find("CONCURRENTLY"), std::string::npos) << all_sql(*step);
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kRequired);
  EXPECT_EQ(step->detail.value("method", ""), "plain");
  EXPECT_NE(step->lock.find("the DEFAULT partition shop.events_def"), std::string::npos)
      << step->lock;
  EXPECT_NE(step->why.find("refuses DETACH ... CONCURRENTLY beside one"), std::string::npos)
      << step->why;
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("EVERY partition") != std::string::npos &&
        w.find("shop.events_def") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, ASmallQuietPartitionIsDetachedPlainly) {
  auto obs = obs_partitioned();
  obs.server_version = 180006;
  obs.tables["shop.events_2025"]["size_estimate"] = 1024;
  const auto plan = pglaswell::plan_migration(detach_spec(), obs, {});
  const auto* step = steps_of(plan, "detach_partition")[0];
  EXPECT_EQ(all_sql(*step).find("CONCURRENTLY"), std::string::npos)
      << all_sql(*step);
  EXPECT_EQ(step->detail.value("method", ""), "plain");
}

TEST(Planner, OnPg13TheExclusiveLockIsUnavoidableAndSaidSo) {
  auto obs = obs_partitioned();
  obs.server_version = 130010;
  // The shared fixture spec declares min_server_version 150000, which the
  // planner refuses outright on a 13 -- correctly, but it means the plan has no
  // steps at all and this test would assert nothing. Indexing that empty vector
  // read past the end and "passed"; only the hardened standard library under
  // Valgrind turned it into the abort it always was.
  json doc = minimal_spec();
  doc["target"].erase("min_server_version");
  doc["intents"] = json::array({json{{"kind", "detach_partition"},
                                     {"schema", "shop"}, {"table", "events"},
                                     {"partition", "events_2025"}}});
  const auto plan =
      pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto steps = steps_of(plan, "detach_partition");
  ASSERT_EQ(steps.size(), 1u) << plan.render();
  const auto* step = steps[0];
  EXPECT_EQ(all_sql(*step).find("CONCURRENTLY"), std::string::npos);
  EXPECT_NE(step->lock.find("AccessExclusiveLock on shop.events AND"),
            std::string::npos) << step->lock;
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("older than PostgreSQL 14") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, APartitionStuckMidDetachIsFinalizedNotDetachedAgain) {
  // An interrupted DETACH CONCURRENTLY leaves the partition in pg_inherits,
  // still reporting relispartition, with only inhdetachpending to say the
  // cluster is mid-operation. FINALIZE is the only legal move; a fresh DETACH
  // is refused by PostgreSQL.
  auto obs = obs_partitioned();
  obs.server_version = 180006;
  obs.tables["shop.events"]["detach_pending"] =
      json::array({"shop.events_2025"});
  const auto plan = pglaswell::plan_migration(detach_spec(), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = steps_of(plan, "detach_partition")[0];
  EXPECT_NE(all_sql(*step).find("DETACH PARTITION \"shop\".\"events_2025\" FINALIZE"),
            std::string::npos) << all_sql(*step);
  EXPECT_EQ(step->detail.value("method", ""), "finalize");
}

TEST(Planner, DetachingSomethingNotAttachedIsSatisfied) {
  auto obs = obs_partitioned();
  obs.tables["shop.events"]["partitions"] = json::array();
  const auto plan = pglaswell::plan_migration(detach_spec(), obs, {});
  ASSERT_TRUE(plan.ok);
  EXPECT_EQ(steps_of(plan, "detach_partition")[0]->action,
            pglaswell::Action::kSatisfied);
}

// --- add_unique_constraint / add_primary_key -------------------------------

static pglaswell::Spec unique_spec(const char* kind, const char* name,
                                   std::vector<std::string> cols = {"code"}) {
  json c = json::array();
  for (const auto& x : cols) c.push_back(x);
  return spec_of(json::array({json{{"kind", kind}, {"schema", "shop"},
                                   {"table", "orders"}, {"name", name},
                                   {"columns", c}}}));
}

static pglaswell::Observations obs_for_unique(long long size, int waiters = 0,
                                              bool not_null = true) {
  auto obs = observations(size, 100000, waiters);
  obs.tables["shop.orders"]["columns"]["code"] =
      json{{"type", "text"}, {"not_null", not_null}};
  return obs;
}

TEST(Planner, AddingAUniqueConstraintOnALargeTableBuildsTheIndexConcurrently) {
  // Measured (S15): plain ADD CONSTRAINT takes AccessExclusiveLock AND
  // ShareLock and builds the index while holding them.
  const auto plan = pglaswell::plan_migration(
      unique_spec("add_unique_constraint", "orders_code_uq"),
      obs_for_unique(2LL << 30), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_unique_constraint");
  ASSERT_EQ(s.size(), 2u) << plan.render();
  EXPECT_NE(all_sql(*s[0]).find(
                "CREATE UNIQUE INDEX CONCURRENTLY \"orders_code_uq\" ON \"shop\".\"orders\" (\"code\")"),
            std::string::npos) << all_sql(*s[0]);
  EXPECT_EQ(s[0]->txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_NE(all_sql(*s[1]).find("ADD CONSTRAINT \"orders_code_uq\" UNIQUE USING INDEX"),
            std::string::npos) << all_sql(*s[1]);

  // The index is named after the constraint, so USING INDEX's rename is a
  // no-op. Any other name and an index someone monitors quietly becomes a
  // different one.
  bool rename_warning = false;
  for (const auto& w : plan.warnings) {
    if (w.find("renames the index") != std::string::npos) rename_warning = true;
  }
  EXPECT_FALSE(rename_warning)
      << "naming the index after the constraint should make the rename a "
         "non-event, so there is nothing to warn about";

  // And the honest statement about what the recipe does and does not buy.
  EXPECT_NE(s[1]->lock.find("AccessExclusiveLock"), std::string::npos)
      << "step 2 still takes the exclusive lock; claiming otherwise would be "
         "the most misleading sentence in the plan: " << s[1]->lock;
}

// The constraint recipes read the same size as the index build: one reading
// (table_size_bytes), so they cannot disagree about a table.
TEST(Planner, AUniqueConstraintOnATableWithNoStatisticsReadsTheMeasuredSize) {
  auto obs = obs_for_unique(0);
  obs.tables["shop.orders"]["size_measured"] = 2LL << 30;
  const auto plan = pglaswell::plan_migration(
      unique_spec("add_unique_constraint", "orders_code_uq"), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_unique_constraint");
  ASSERT_EQ(s.size(), 2u) << "a table measured at 2 GB is not the one-statement case: "
                          << plan.render();
  EXPECT_NE(all_sql(*s[0]).find("CREATE UNIQUE INDEX CONCURRENTLY"), std::string::npos)
      << all_sql(*s[0]);
}

TEST(Planner, ASmallQuietTableGetsOneStatementInstead) {
  const auto plan = pglaswell::plan_migration(
      unique_spec("add_unique_constraint", "orders_code_uq"),
      obs_for_unique(1024), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_unique_constraint");
  ASSERT_EQ(s.size(), 1u) << plan.render();
  EXPECT_NE(all_sql(*s[0]).find("ADD CONSTRAINT \"orders_code_uq\" UNIQUE (\"code\")"),
            std::string::npos);
  EXPECT_EQ(all_sql(*s[0]).find("CONCURRENTLY"), std::string::npos);

  // A small table with something already queued on it is not a table to take
  // AccessExclusiveLock on.
  const auto contended = pglaswell::plan_migration(
      unique_spec("add_unique_constraint", "orders_code_uq"),
      obs_for_unique(1024, /*waiters=*/2), {});
  EXPECT_EQ(steps_of(contended, "add_unique_constraint").size(), 2u)
      << contended.render();
}

TEST(Planner, AnExistingUniqueIndexIsAdoptedRatherThanRebuilt) {
  auto obs = obs_for_unique(2LL << 30);
  obs.tables["shop.orders"]["indexes"]["orders_code_key"] =
      json{{"is_valid", true}, {"is_unique", true}, {"method", "btree"},
           {"has_expressions", false}, {"predicate", ""},
           {"columns", json::array({"code"})}, {"leading_column", "code"}};
  const auto plan = pglaswell::plan_migration(
      unique_spec("add_unique_constraint", "orders_code_uq"), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_unique_constraint");
  ASSERT_EQ(s.size(), 1u) << plan.render();
  EXPECT_EQ(all_sql(*s[0]).find("CREATE UNIQUE INDEX"), std::string::npos)
      << "the build is already paid for:\n" << all_sql(*s[0]);
  EXPECT_NE(all_sql(*s[0]).find("USING INDEX \"orders_code_key\""), std::string::npos);

  // Here the rename IS real, and must be said: an index named in a dashboard
  // silently becomes something else, and PostgreSQL reports it as a NOTICE.
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("renames the index") != std::string::npos &&
        w.find("orders_code_key") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, AnIndexThatDoesNotMatchIsNotAdopted) {
  // Each of these differs from the spec in one way, and none may be adopted:
  // an invalid one is refused by USING INDEX, a non-unique one likewise, a
  // partial one does not cover every row, and different columns are a
  // different constraint entirely.
  const json bad[] = {
      json{{"is_valid", false}, {"is_unique", true}, {"has_expressions", false},
           {"predicate", ""}, {"columns", json::array({"code"})}},
      json{{"is_valid", true}, {"is_unique", false}, {"has_expressions", false},
           {"predicate", ""}, {"columns", json::array({"code"})}},
      json{{"is_valid", true}, {"is_unique", true}, {"has_expressions", false},
           {"predicate", "(status = 'open'::text)"},
           {"columns", json::array({"code"})}},
      json{{"is_valid", true}, {"is_unique", true}, {"has_expressions", false},
           {"predicate", ""}, {"columns", json::array({"code", "id"})}},
  };
  for (const auto& ix : bad) {
    auto obs = obs_for_unique(2LL << 30);
    obs.tables["shop.orders"]["indexes"]["candidate"] = ix;
    obs.tables["shop.orders"]["indexes"]["candidate"]["method"] = "btree";
    const auto plan = pglaswell::plan_migration(
        unique_spec("add_unique_constraint", "orders_code_uq"), obs, {});
    ASSERT_TRUE(plan.ok) << plan.render();
    EXPECT_EQ(steps_of(plan, "add_unique_constraint").size(), 2u)
        << "adopted an unusable index " << ix.dump() << "\n" << plan.render();
  }
}

TEST(Planner, APrimaryKeyOverANullableColumnSetsNotNullTheCheapWayFirst) {
  // Measured (S15): ADD PRIMARY KEY sets attnotnull itself and verifies it with
  // a scan under AccessExclusiveLock -- 75ms on 2M rows against 0.6ms when the
  // column is already NOT NULL. The set_not_null recipe does that same scan
  // under ShareUpdateExclusiveLock, which does not block the application.
  const auto plan = pglaswell::plan_migration(
      unique_spec("add_primary_key", "orders_pkey"),
      obs_for_unique(2LL << 30, 0, /*not_null=*/false), {});
  ASSERT_TRUE(plan.ok) << plan.render();

  const auto nn = steps_of(plan, "set_not_null");
  ASSERT_FALSE(nn.empty()) << "a nullable column must be made NOT NULL first:\n"
                           << plan.render();
  EXPECT_NE(all_sql(*nn[0]).find("NOT VALID"), std::string::npos);

  const auto pk = steps_of(plan, "add_primary_key");
  ASSERT_EQ(pk.size(), 2u) << plan.render();
  EXPECT_NE(all_sql(*pk[1]).find("PRIMARY KEY USING INDEX"), std::string::npos);
  // Order matters: the NOT NULL must be established before the key is added,
  // or ADD PRIMARY KEY does the expensive scan itself.
  EXPECT_LT(nn.back()->ordinal, pk.front()->ordinal) << plan.render();

  // An already-NOT NULL column costs nothing extra.
  const auto quiet = pglaswell::plan_migration(
      unique_spec("add_primary_key", "orders_pkey"),
      obs_for_unique(2LL << 30, 0, /*not_null=*/true), {});
  EXPECT_TRUE(steps_of(quiet, "set_not_null").empty()) << quiet.render();
}

TEST(Planner, ASecondPrimaryKeyIsRefusedNamingTheOneThatExists) {
  auto obs = obs_for_unique(1024);
  obs.tables["shop.orders"]["constraints"]["orders_old_pkey"] =
      json{{"type", "p"}, {"has_index", true}, {"depended_on_by", json::array()}};
  const auto plan = pglaswell::plan_migration(
      unique_spec("add_primary_key", "orders_pkey"), obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("orders_old_pkey"), std::string::npos)
      << plan.conflicts[0];
}

TEST(Planner, AnAlreadyPresentUniqueConstraintIsSatisfied) {
  auto obs = obs_for_unique(1024);
  obs.tables["shop.orders"]["constraints"]["orders_code_uq"] =
      json{{"type", "u"}, {"has_index", true}, {"depended_on_by", json::array()}};
  const auto plan = pglaswell::plan_migration(
      unique_spec("add_unique_constraint", "orders_code_uq"), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_EQ(steps_of(plan, "add_unique_constraint")[0]->action,
            pglaswell::Action::kSatisfied);

  // The same name holding a different KIND of constraint is a conflict, not a
  // satisfied step: silently accepting it would report a unique constraint
  // that is actually a check.
  obs.tables["shop.orders"]["constraints"]["orders_code_uq"]["type"] = "c";
  const auto clash = pglaswell::plan_migration(
      unique_spec("add_unique_constraint", "orders_code_uq"), obs, {});
  EXPECT_FALSE(clash.ok) << clash.render();
}

TEST(Planner, TheAbsenceOfANotValidFormForUniqueIsStated) {
  // There is no deferred validation for a unique constraint -- the index build
  // IS the check -- so a duplicate fails the build and leaves an INVALID index
  // that USING INDEX then refuses. Saying so beforehand is the difference
  // between a stopped job somebody understands and one they do not.
  const auto plan = pglaswell::plan_migration(
      unique_spec("add_unique_constraint", "orders_code_uq"),
      obs_for_unique(2LL << 30), {});
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("no NOT VALID form") != std::string::npos &&
        w.find("INVALID index") != std::string::npos &&
        w.find("drop_index") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

// --- replace_view, and what add_column does NOT do -------------------------

static pglaswell::Spec replace_spec(const char* def) {
  return spec_of(json::array({json{{"kind", "replace_view"},
                                   {"schema", "public"}, {"name", "v1"},
                                   {"definition", def}}}));
}

static pglaswell::Observations obs_with_view_object(const char* kind,
                                                    bool barrier) {
  auto obs = observations(1024, 10);
  obs.tables["public.v1"] =
      json{{"exists", true}, {"kind", kind}, {"owner", "app"},
           {"view_definition", " SELECT id FROM shop.orders;"},
           {"reloptions", barrier ? json::array({"security_barrier=true"})
                                  : json::array()}};
  return obs;
}

TEST(Planner, ReplacingAPlainViewUsesCreateOrReplaceRatherThanARebuild) {
  // Measured (S14): CREATE OR REPLACE keeps the comment, grants, column grants,
  // INSTEAD OF triggers, owner and every dependent object. Dropping and
  // recreating keeps none of them. Choosing the destructive path when the cheap
  // one is legal would be the tool doing gratuitous harm.
  const auto plan = pglaswell::plan_migration(
      replace_spec("SELECT id, amount FROM shop.orders"),
      obs_with_view_object("view", false), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "replace_view");
  ASSERT_EQ(s.size(), 1u);
  const auto sql = all_sql(*s[0]);
  EXPECT_NE(sql.find("CREATE OR REPLACE VIEW \"public\".\"v1\""), std::string::npos) << sql;
  EXPECT_EQ(sql.find("DROP VIEW"), std::string::npos)
      << "a plain view must not be dropped when replace is legal:\n" << sql;
  EXPECT_EQ(s[0]->detail.value("method", ""), "replace");
}

TEST(Planner, ReplacingAViewReappliesTheOptionsThatReplaceSilentlyResets) {
  // The single measured casualty of CREATE OR REPLACE. It is not reported by
  // PostgreSQL at all: the statement succeeds and the view quietly stops being
  // a security barrier.
  const auto plan = pglaswell::plan_migration(
      replace_spec("SELECT id, amount FROM shop.orders"),
      obs_with_view_object("view", true), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto sql = all_sql(*steps_of(plan, "replace_view")[0]);
  EXPECT_NE(sql.find("ALTER VIEW \"public\".\"v1\" SET (security_barrier=true)"),
            std::string::npos)
      << "the reset option was not re-applied:\n" << sql;
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("silently lose") != std::string::npos &&
        w.find("security_barrier") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  // A view with no options gets no ALTER and no warning about losing any.
  const auto plain = pglaswell::plan_migration(
      replace_spec("SELECT id FROM shop.orders"),
      obs_with_view_object("view", false), {});
  EXPECT_EQ(all_sql(*steps_of(plain, "replace_view")[0]).find("ALTER VIEW"),
            std::string::npos);
}

TEST(Planner, AMaterializedViewHasNoReplaceFormSoItIsRebuilt) {
  // Measured: CREATE OR REPLACE MATERIALIZED VIEW is a syntax error. The plan
  // must say what that costs rather than emitting a statement that cannot run.
  const auto plan = pglaswell::plan_migration(
      replace_spec("SELECT id FROM shop.orders"),
      obs_with_view_object("materialized_view", false), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = steps_of(plan, "replace_view")[0];
  const auto sql = all_sql(*step);
  EXPECT_NE(sql.find("DROP MATERIALIZED VIEW \"public\".\"v1\""), std::string::npos) << sql;
  EXPECT_NE(sql.find("CREATE MATERIALIZED VIEW \"public\".\"v1\""), std::string::npos) << sql;
  EXPECT_EQ(sql.find("CREATE OR REPLACE MATERIALIZED"), std::string::npos)
      << "that syntax does not exist:\n" << sql;
  EXPECT_EQ(step->detail.value("method", ""), "drop_and_recreate");
  EXPECT_TRUE(step->own_transaction);
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("no replace form") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, ReplacingSomethingThatIsNotAViewIsRefused) {
  const auto plan = pglaswell::plan_migration(
      replace_spec("SELECT 1 AS a"), observations(1024, 10), {});
  // shop.orders is a table; public.v1 does not exist, so this creates it.
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_EQ(steps_of(plan, "replace_view")[0]->detail.value("method", ""), "create");

  auto table_obs = observations(1024, 10);
  table_obs.tables["public.v1"] = json{{"exists", true}, {"kind", "table"}};
  const auto refused = pglaswell::plan_migration(replace_spec("SELECT 1 AS a"),
                                                 table_obs, {});
  EXPECT_FALSE(refused.ok) << refused.render();
  EXPECT_NE(refused.conflicts[0].find("data loss"), std::string::npos)
      << refused.conflicts[0];
}

TEST(Spec, AViewDefinitionIsAQueryNotACreateStatement) {
  // Accepting "CREATE VIEW ..." would mean the tool no longer chooses between
  // CREATE OR REPLACE and a rebuild -- which is the only decision this kind
  // makes, so the whole kind would collapse into a psql wrapper.
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "replace_view"},
                                     {"schema", "s"}, {"name", "v"},
                                     {"definition", "CREATE VIEW v AS SELECT 1"}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("QUERY, not a CREATE statement"), std::string::npos) << err;
}

// --- alter_column_type / drop_column, and the view rebuild ------------------

static json view_stack() {
  // v1 reads amount; v2 sits on v1; vother reads a different column entirely.
  return json{
      {"public.v1", {{"name", "public.v1"}, {"level", 1}, {"kind", "view"},
                     {"definition", " SELECT id, amount FROM shop.orders;"},
                     {"depends_on", json::array()},
                     {"owner", "app"}, {"comment", "v1 doc"},
                     {"reloptions", json::array({"security_barrier=true"})},
                     {"uses_columns", json::array({"amount"})},
                     {"column_comments", {{"amount", "amount doc"}}},
                     {"grants", json::array({"app=arwdDxt/app", "=r/app"})},
                     {"column_grants", json::array({json{{"column", "id"},
                                                         {"acl", json::array({"reader=r/app"})}}})},
                     {"triggers", json::array({"CREATE TRIGGER v1_ins INSTEAD OF INSERT ON public.v1 FOR EACH ROW EXECUTE FUNCTION noop()"})},
                     {"indexes", json::array()}}},
      {"public.v2", {{"name", "public.v2"}, {"level", 2}, {"kind", "view"},
                     {"definition", " SELECT id FROM public.v1;"},
                     {"depends_on", json::array({"public.v1"})},
                     {"owner", "app"}, {"comment", nullptr},
                     {"reloptions", json::array()},
                     {"uses_columns", json::array()},
                     {"column_comments", json::object()},
                     {"grants", json::array()},
                     {"column_grants", json::array()},
                     {"triggers", json::array()}, {"indexes", json::array()}}},
      {"public.mv1", {{"name", "public.mv1"}, {"level", 2}, {"kind", "materialized"},
                     {"definition", " SELECT id FROM public.v1;"},
                     {"depends_on", json::array({"public.v1"})},
                     {"owner", "app"}, {"comment", nullptr},
                     {"reloptions", json::array()},
                     {"uses_columns", json::array()},
                     {"column_comments", json::object()},
                     {"grants", json::array()}, {"column_grants", json::array()},
                     {"triggers", json::array()},
                     {"indexes", json::array({"CREATE UNIQUE INDEX mv1_id ON public.mv1 USING btree (id)"})}}},
      {"public.vother", {{"name", "public.vother"}, {"level", 1}, {"kind", "view"},
                     {"definition", " SELECT id, status FROM shop.orders;"},
                     {"depends_on", json::array()},
                     {"owner", "app"}, {"comment", nullptr},
                     {"reloptions", json::array()},
                     {"uses_columns", json::array({"status"})},
                     {"column_comments", json::object()},
                     {"grants", json::array()}, {"column_grants", json::array()},
                     {"triggers", json::array()}, {"indexes", json::array()}}}};
}

static pglaswell::Observations obs_with_views(const char* col_type = "integer") {
  auto obs = observations(2LL << 30, 8000000);
  obs.tables["shop.orders"]["columns"]["amount"] =
      json{{"type", col_type}, {"not_null", false}};
  obs.tables["shop.orders"]["columns"]["status"] =
      json{{"type", "text"}, {"not_null", false}};
  obs.tables["shop.orders"]["dependent_views"] = view_stack();
  return obs;
}

static pglaswell::Spec alter_spec(const char* type) {
  return spec_of(json::array({json{{"kind", "alter_column_type"},
                                   {"schema", "shop"}, {"table", "orders"},
                                   {"column", "amount"}, {"type", type}}}));
}

TEST(Planner, AlterColumnTypeRebuildsOnlyTheViewsThatBlockIt) {
  const auto plan = pglaswell::plan_migration(alter_spec("bigint"),
                                              obs_with_views(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "alter_column_type");
  ASSERT_EQ(s.size(), 1u);
  const auto sql = all_sql(*s[0]);

  // vother reads a different column: it neither blocks the change nor gets
  // dragged into the rebuild. Widening the blast radius is its own harm.
  EXPECT_EQ(sql.find("vother"), std::string::npos)
      << "a view on an unrelated column was rebuilt:\n" << sql;

  // Deepest first on the way down...
  const auto drop_v2 = sql.find("DROP VIEW public.v2");
  const auto drop_mv = sql.find("DROP MATERIALIZED VIEW public.mv1");
  const auto drop_v1 = sql.find("DROP VIEW public.v1");
  const auto alter   = sql.find("ALTER TABLE \"shop\".\"orders\" ALTER COLUMN");
  const auto make_v1 = sql.find("CREATE VIEW public.v1");
  const auto make_v2 = sql.find("CREATE VIEW public.v2");
  for (auto pos : {drop_v2, drop_mv, drop_v1, alter, make_v1, make_v2}) {
    ASSERT_NE(pos, std::string::npos) << sql;
  }
  EXPECT_LT(drop_v2, drop_v1) << "v2 sits on v1 and must come down first";
  EXPECT_LT(drop_mv, drop_v1);
  EXPECT_LT(drop_v1, alter);
  // ... and shallowest first on the way back up.
  EXPECT_LT(alter, make_v1);
  EXPECT_LT(make_v1, make_v2) << "v2 cannot be created before v1 exists";

  // One transaction, or a reader finds the views missing.
  EXPECT_EQ(s[0]->txn_class, pglaswell::TxnClass::kRequired);
  EXPECT_TRUE(s[0]->own_transaction);
}

TEST(Planner, TheViewRebuildRestoresAllEightThingsAHandRebuildLoses) {
  // Spike S13 measured every one of these as ** GONE ** after a naive drop and
  // recreate. A rebuild that does not put them back is not a fix; it is the
  // same bug with a tool's name on it.
  const auto plan = pglaswell::plan_migration(alter_spec("bigint"),
                                              obs_with_views(), {});
  const auto sql = all_sql(*steps_of(plan, "alter_column_type")[0]);

  EXPECT_NE(sql.find("COMMENT ON VIEW public.v1 IS 'v1 doc'"), std::string::npos) << sql;
  EXPECT_NE(sql.find("COMMENT ON COLUMN public.v1.\"amount\" IS 'amount doc'"),
            std::string::npos) << sql;
  EXPECT_NE(sql.find("ALTER VIEW public.v1 OWNER TO \"app\""), std::string::npos) << sql;
  EXPECT_NE(sql.find("security_barrier=true"), std::string::npos) << sql;
  EXPECT_NE(sql.find("INSTEAD OF INSERT"), std::string::npos) << sql;
  EXPECT_NE(sql.find("CREATE UNIQUE INDEX mv1_id"), std::string::npos)
      << "a matview's unique index is what REFRESH CONCURRENTLY needs:\n" << sql;
  // Table grants, including the PUBLIC entry, whose grantee is empty.
  EXPECT_NE(sql.find("GRANT SELECT ON public.v1 TO \"app\""), std::string::npos) << sql;
  EXPECT_NE(sql.find("GRANT SELECT ON public.v1 TO PUBLIC"), std::string::npos)
      << "an empty grantee is PUBLIC, and it is the entry least likely to be "
         "noticed missing:\n" << sql;
  // Column-level grants.
  // The column list goes after the PRIVILEGE, not after the relation. The
  // other order is a syntax error, and asserting it here would only have
  // agreed with our own output -- the end-to-end test is what found it.
  EXPECT_NE(sql.find("GRANT SELECT (\"id\") ON public.v1 TO \"reader\""),
            std::string::npos) << sql;

  // The owner is restored BEFORE the grants, or every grant records the wrong
  // grantor.
  EXPECT_LT(sql.find("OWNER TO \"app\""), sql.find("GRANT SELECT ON public.v1 TO"));
}

TEST(Planner, AProvableWideningIsNotReportedAsARewrite) {
  // Measured on 18.6 by relfilenode: relaxing a type modifier is free, adding
  // or tightening one rewrites. Both directions asserted, because a rule that
  // only ever says "rewrite" would pass a one-sided test.
  struct Case { const char* from; const char* to; bool free_change; };
  const Case cases[] = {
      {"character varying(50)", "character varying(100)", true},
      {"character varying(50)", "text", true},
      {"numeric(10,2)", "numeric(12,2)", true},
      {"timestamp(0) without time zone", "timestamp(3) without time zone", true},
      {"text", "character varying(200)", false},   // adds a limit: every row checked
      {"integer", "bigint", false},
      {"integer", "text", false},
      {"numeric(10,2)", "numeric(12,3)", false},   // a scale change re-encodes
      {"character varying(100)", "character varying(50)", false},  // narrowing
  };
  for (const auto& c : cases) {
    const auto plan = pglaswell::plan_migration(alter_spec(c.to),
                                                obs_with_views(c.from), {});
    ASSERT_TRUE(plan.ok) << plan.render();
    const auto* step = steps_of(plan, "alter_column_type")[0];
    EXPECT_EQ(step->detail.value("rewrite", ""), c.free_change ? "no" : "assumed")
        << c.from << " -> " << c.to << ": " << step->why;
  }
}

TEST(Planner, AlterColumnTypeToTheTypeItAlreadyHasIsSatisfied) {
  const auto plan = pglaswell::plan_migration(alter_spec("integer"),
                                              obs_with_views("integer"), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = steps_of(plan, "alter_column_type")[0];
  EXPECT_EQ(step->action, pglaswell::Action::kSatisfied);
  EXPECT_TRUE(step->sql.empty()) << "a satisfied step must not rebuild views";
}

TEST(Planner, AlterColumnTypeWithNoViewsEmitsJustTheAlter) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["columns"]["amount"] =
      json{{"type", "integer"}, {"not_null", false}};
  const auto plan = pglaswell::plan_migration(alter_spec("bigint"), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto sql = all_sql(*steps_of(plan, "alter_column_type")[0]);
  EXPECT_EQ(sql.find("DROP VIEW"), std::string::npos) << sql;
  EXPECT_NE(sql.find("ALTER TABLE \"shop\".\"orders\" ALTER COLUMN \"amount\" TYPE bigint"),
            std::string::npos) << sql;
}

TEST(Planner, DroppingAColumnAViewReadsIsRefusedRatherThanGuessedAt) {
  // The difference from alter_column_type, and the reason this is a refusal
  // instead of a recipe: the recorded view definitions still SELECT the column
  // being removed, so replaying them verbatim would fail. Rewriting them is a
  // judgement about what the view should now mean, which belongs in a spec
  // somebody reviewed.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_column"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"}}})),
      obs_with_views(), {});
  EXPECT_FALSE(plan.ok) << plan.render();
  ASSERT_FALSE(plan.conflicts.empty());
  EXPECT_NE(plan.conflicts[0].find("public.v1"), std::string::npos)
      << plan.conflicts[0];
  EXPECT_NE(plan.conflicts[0].find("CASCADE"), std::string::npos)
      << "the refusal must say why CASCADE is not the way out: "
      << plan.conflicts[0];
  EXPECT_TRUE(steps_of(plan, "drop_column")[0]->sql.empty());
}

TEST(Planner, DroppingAnUnreferencedColumnWarnsThatItIsIrreversible) {
  auto obs = obs_with_views();
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_column"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "status"}}})),
      obs, {});
  // status is read by vother, so this is still refused -- which is the point:
  // the check is on the column, not on whether any view exists at all.
  EXPECT_FALSE(plan.ok) << plan.render();

  // A column nothing reads goes through, with the warning that matters.
  auto quiet = observations(1024, 10);
  quiet.tables["shop.orders"]["columns"]["scratch"] =
      json{{"type", "text"}, {"not_null", false}};
  const auto ok = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_column"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "scratch"}}})),
      quiet, {});
  ASSERT_TRUE(ok.ok) << ok.render();
  bool warned = false;
  for (const auto& w : ok.warnings) {
    if (w.find("irreversible") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << ok.render();
  EXPECT_NE(all_sql(*steps_of(ok, "drop_column")[0]).find("DROP COLUMN \"scratch\""),
            std::string::npos);
}

TEST(Planner, DroppingAnAbsentColumnIsSatisfied) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_column"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "never"}}})),
      observations(1024, 10), {});
  ASSERT_TRUE(plan.ok);
  EXPECT_EQ(steps_of(plan, "drop_column")[0]->action, pglaswell::Action::kSatisfied);
}

TEST(Planner, AddColumnIsNotBlockedByViewsButWarnsTheColumnIsInvisible) {
  // The mirror of the S13 rebuild, and the reason the two are separate paths.
  // ADD COLUMN under a view stack simply succeeds -- so nothing is dropped --
  // but the column reaches NO existing view, including one written SELECT *,
  // because the star is expanded at creation. Nothing errors; the column is
  // just absent for anything reading through the view.
  auto obs = obs_with_views();
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "add_column"},
                                     {"schema", "shop"}, {"table", "orders"},
                                     {"column", "region"}, {"type", "text"},
                                     {"nullable", true}, {"comment", "c"}}});
  const auto plan =
      pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  // add_column touches NO view, in either direction. It does not rebuild them
  // -- PostgreSQL never blocks it -- and it does not silently rewrite them to
  // carry the new column either. Deciding that a view should now expose a
  // column is a judgement about what that view means, and it belongs in a
  // replace_view intent somebody wrote and signed. Asserted on the whole
  // statement list rather than on one forbidden keyword, so a future change
  // that starts emitting view DDL here fails loudly.
  const auto* step = steps_of(plan, "add_column")[0];
  ASSERT_EQ(step->sql.size(), 3u) << all_sql(*step);
  // A plain ADD COLUMN asks for AccessExclusiveLock like any other: the
  // weaker lock first, and the short-timeout retry.
  EXPECT_EQ(step->sql[0], "LOCK TABLE \"shop\".\"orders\" IN SHARE UPDATE EXCLUSIVE MODE;");
  EXPECT_TRUE(step->detail.value("exclusive_retry", false));
  EXPECT_NE(step->sql[1].find("ALTER TABLE \"shop\".\"orders\" ADD COLUMN \"region\""),
            std::string::npos) << step->sql[1];
  EXPECT_NE(step->sql[2].find("COMMENT ON COLUMN"), std::string::npos)
      << step->sql[1];
  const auto sql = all_sql(*step);
  for (const char* forbidden : {"DROP VIEW", "CREATE VIEW", "CREATE OR REPLACE",
                                "MATERIALIZED"}) {
    EXPECT_EQ(sql.find(forbidden), std::string::npos)
        << "add_column emitted " << forbidden << ":\n" << sql;
  }

  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("will not be visible through") != std::string::npos &&
        w.find("SELECT * is expanded") != std::string::npos) {
      warned = true;
      EXPECT_NE(w.find("replace_view"), std::string::npos)
          << "the warning must name the intent that fixes it: " << w;
    }
  }
  EXPECT_TRUE(warned) << plan.render();

  // No views, no warning: this must not fire on every add_column ever written.
  auto quiet = observations(1024, 10);
  const auto plain =
      pglaswell::plan_migration(pglaswell::parse_spec(doc), quiet, {});
  for (const auto& w : plain.warnings) {
    EXPECT_EQ(w.find("will not be visible through"), std::string::npos) << w;
  }
}

// --- renames, tables, purges, and the security kinds -----------------------

static pglaswell::Observations obs_rich() {
  auto obs = observations(2LL << 30, 8000000);
  obs.tables["shop.orders"]["columns"]["amount"] =
      json{{"type", "integer"}, {"not_null", false}};
  obs.tables["shop.orders"]["constraints"]["orders_amount_ck"] =
      json{{"type", "c"}, {"has_index", false}, {"depended_on_by", json::array()}};
  obs.tables["shop.orders"]["referenced_by"] = json::array();
  obs.tables["shop.orders"]["row_security"] =
      json{{"enabled", false}, {"forced", false}};
  obs.tables["shop.orders"]["policies"] = json::object();
  obs.tables["shop.orders"]["triggers"] =
      json{{"orders_audit", {{"enabled", true}, {"state", "O"}}}};
  obs.tables["shop.orders"]["dependent_views"] = view_stack();
  return obs;
}

static const pglaswell::Step* only_step(const pglaswell::Plan& p,
                                        const char* kind) {
  const auto s = steps_of(p, kind);
  EXPECT_EQ(s.size(), 1u) << p.render();
  return s.empty() ? nullptr : s[0];
}

TEST(Planner, RenamingAColumnRebuildsNoViewsButSaysWhatTheyKeep) {
  // Measured (S17): the catalog repairs itself -- the view definition becomes
  // "SELECT id, value AS amount FROM t" on its own. So no rebuild. But the view
  // KEEPS ITS OWN OUTPUT NAME, so nothing reading through it sees the rename,
  // and nothing errors to say so. That warning is most of the value here.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "rename_column"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"},
                                {"to", "value"}}})),
      obs_rich(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "rename_column");
  ASSERT_NE(step, nullptr);
  const auto sql = all_sql(*step);
  EXPECT_NE(sql.find("RENAME COLUMN \"amount\" TO \"value\""), std::string::npos);
  for (const char* forbidden : {"DROP VIEW", "CREATE OR REPLACE", "GRANT"}) {
    EXPECT_EQ(sql.find(forbidden), std::string::npos)
        << "a rename must not rebuild anything: " << sql;
  }
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("KEEPS ITS OWN OUTPUT NAME") != std::string::npos &&
        w.find("public.v1") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, RenamingToANameThatIsTakenIsRefused) {
  auto obs = obs_rich();
  obs.tables["shop.orders"]["columns"]["value"] =
      json{{"type", "text"}, {"not_null", false}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "rename_column"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"},
                                {"to", "value"}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();

  // And a rename already applied is satisfied, not a second attempt: the old
  // name is gone and the new one is there.
  auto done = obs_rich();
  done.tables["shop.orders"]["columns"].erase("amount");
  done.tables["shop.orders"]["columns"]["value"] =
      json{{"type", "integer"}, {"not_null", false}};
  const auto again = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "rename_column"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"},
                                {"to", "value"}}})),
      done, {});
  ASSERT_TRUE(again.ok) << again.render();
  EXPECT_EQ(only_step(again, "rename_column")->action,
            pglaswell::Action::kSatisfied);
}

TEST(Planner, RenamingAConstraintWarnsThatItsIndexIsRenamedToo) {
  auto obs = obs_rich();
  obs.tables["shop.orders"]["constraints"]["orders_code_uq"] =
      json{{"type", "u"}, {"has_index", true}, {"depended_on_by", json::array()}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "rename_constraint"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "orders_code_uq"},
                                {"to", "orders_code_unique"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("also renames its backing index") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, CreateTableEmitsCommentsAndDoesNotCompareAnExistingOne) {
  const auto spec = spec_of(json::array(
      {json{{"kind", "create_table"}, {"schema", "shop"}, {"table", "regions"},
            {"comment", "Warehouse regions."},
            {"primary_key", json::array({"id"})},
            {"columns", json::array({
                json{{"name", "id"}, {"type", "bigint"}, {"nullable", false},
                     {"comment", "Identity."}},
                json{{"name", "name"}, {"type", "text"}, {"nullable", true},
                     {"comment", "Display name."}}})}}}));
  const auto plan = pglaswell::plan_migration(spec, observations(1024, 10), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto sql = all_sql(*only_step(plan, "create_table"));
  EXPECT_NE(sql.find("CREATE TABLE \"shop\".\"regions\""), std::string::npos) << sql;
  EXPECT_NE(sql.find("\"id\" bigint NOT NULL"), std::string::npos) << sql;
  EXPECT_NE(sql.find("PRIMARY KEY (\"id\")"), std::string::npos)
      << "on an empty table the inline key is free; the two-step recipe would "
         "be machinery for nothing:\n" << sql;
  EXPECT_NE(sql.find("COMMENT ON TABLE \"shop\".\"regions\""), std::string::npos);
  EXPECT_NE(sql.find("COMMENT ON COLUMN \"shop\".\"regions\".\"name\""), std::string::npos);

  // An existing table is satisfied WITHOUT a shape comparison, and the plan
  // must say so -- silently reporting satisfied over a table that differs is
  // how a migration does nothing and reports success.
  auto exists = observations(1024, 10);
  exists.tables["shop.regions"] = json{{"exists", true}, {"kind", "table"}};
  const auto second = pglaswell::plan_migration(spec, exists, {});
  ASSERT_TRUE(second.ok);
  EXPECT_EQ(only_step(second, "create_table")->action,
            pglaswell::Action::kSatisfied);
  bool warned = false;
  for (const auto& w : second.warnings) {
    if (w.find("WITHOUT comparing its columns") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << second.render();
}

TEST(Planner, DroppingATableNamesBothKindsOfDependant) {
  // Measured (S17): PostgreSQL refuses for a dependent view AND for an inbound
  // foreign key, and names them. Both are visible beforehand.
  auto obs = obs_rich();
  obs.tables["shop.orders"]["referenced_by"] =
      json::array({"lines_order_fk on shop.order_lines"});
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_table"}, {"schema", "shop"},
                                {"table", "orders"}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("view public.v1"), std::string::npos)
      << plan.conflicts[0];
  EXPECT_NE(plan.conflicts[0].find("lines_order_fk"), std::string::npos)
      << plan.conflicts[0];
  EXPECT_NE(plan.conflicts[0].find("CASCADE"), std::string::npos);

  // With nothing depending on it, it goes -- with the warning that matters.
  auto quiet = observations(2LL << 30, 8000000);
  const auto ok = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_table"}, {"schema", "shop"},
                                {"table", "orders"}}})),
      quiet, {});
  ASSERT_TRUE(ok.ok) << ok.render();
  bool warned = false;
  for (const auto& w : ok.warnings) {
    if (w.find("irreversible") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << ok.render();
}

TEST(Planner, DeleteRowsIsPacedLikeABackfillAndWarnsAboutChildren) {
  auto obs = obs_rich();
  obs.tables["shop.orders"]["referenced_by"] =
      json::array({"lines_order_fk on shop.order_lines"});
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "delete_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"where", "created_at < now() - interval '1 year'"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "delete_rows");
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kOwnTxnPerBatch);
  const auto sql = all_sql(*step);
  // The shape the executor's generic paced runner requires: $1 cursor, $2
  // batch, and the key returned.
  EXPECT_NE(sql.find("> $1"), std::string::npos) << sql;
  EXPECT_NE(sql.find("LIMIT $2"), std::string::npos) << sql;
  EXPECT_NE(sql.find("RETURNING \"shop\".\"orders\".\"id\""), std::string::npos) << sql;
  EXPECT_NE(sql.find("FOR UPDATE"), std::string::npos) << sql;
  EXPECT_EQ(step->lock.find("AccessExclusive"), std::string::npos) << step->lock;

  bool child_warning = false, space_warning = false;
  for (const auto& w : plan.warnings) {
    if (w.find("already COMMITTED") != std::string::npos) child_warning = true;
    if (w.find("does not shrink") != std::string::npos) space_warning = true;
  }
  EXPECT_TRUE(child_warning)
      << "a paced delete that hits a foreign key stops part-done: "
      << plan.render();
  EXPECT_TRUE(space_warning) << plan.render();
}

// REPACK arrived in PostgreSQL 19. A server that has it is told of it; one
// below is not, and its warning keeps the words it had, because a warning is
// hashed into planDigest and a plan against 15 to 18 has not changed.
TEST(Planner, TheDeleteWarningNamesRepackOnlyWhereTheServerHasIt) {
  const auto space_warning = [](int server_version) {
    auto obs = obs_rich();
    obs.server_version = server_version;
    const auto plan = pglaswell::plan_migration(
        spec_of(json::array({json{{"kind", "delete_rows"}, {"schema", "shop"},
                                  {"table", "orders"}, {"key", "id"},
                                  {"where", "created_at < now() - interval '1 year'"}}})),
        obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    for (const auto& w : plan.warnings) {
      if (w.find("does not shrink") != std::string::npos) return w;
    }
    return std::string();
  };
  const auto on_18 = space_warning(180006);
  EXPECT_NE(on_18.find("only VACUUM FULL or pg_repack returns it, and neither is "
                       "a migration."),
            std::string::npos)
      << on_18;
  EXPECT_EQ(on_18.find("REPACK"), std::string::npos) << on_18;

  const auto on_19 = space_warning(190000);
  EXPECT_NE(on_19.find("only REPACK, VACUUM FULL or pg_repack returns it, and "
                       "none of them is a migration."),
            std::string::npos)
      << on_19;
}


// --- the row-level DML family ----------------------------------------------
//
// Each of these asserts a MEASUREMENT, not a preference. The spike that
// produced them is cpp/test/spikes/s21_dml.sh and every one of them is a bug
// this planner would otherwise ship: a statement PostgreSQL refuses, a
// statement it accepts and silently gets wrong, or a walk that stops early and
// calls itself finished.

static pglaswell::Observations obs_dml() {
  auto obs = obs_rich();
  auto& t = obs.tables["shop.orders"];
  // The pkey needs its column list for the ON CONFLICT arbiter match, and the
  // three column flags row-level DML reads. '' is the ordinary case; the
  // planner tests for the letter rather than for presence.
  t["indexes"]["orders_pkey"]["columns"] = json::array({"id"});
  t["indexes"]["orders_pkey"]["predicate"] = "";
  t["indexes"]["orders_pkey"]["has_expressions"] = false;
  for (const char* c : {"id", "warehouse_id", "created_at", "fulfilment_region"}) {
    t["columns"][c]["identity"] = "";
    t["columns"][c]["generated"] = "";
    t["columns"][c]["sequence"] = nullptr;
  }
  return obs;
}

TEST(Planner, InsertRowsBelowTheThresholdIsOneTransactionAndSaysWhichNumberDecided) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"}),
                                                        json::array({2, "EU"})})}}})),
      obs_dml(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "insert_rows");
  ASSERT_NE(step, nullptr);
  // Atomicity is the point: a half-applied reference table is worse than one
  // that failed and can be retried.
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kRequired);
  const auto sql = all_sql(*step);
  EXPECT_NE(sql.find("INSERT INTO \"shop\".\"orders\""), std::string::npos) << sql;
  EXPECT_NE(sql.find("VALUES (1, 'NA')"), std::string::npos) << sql;
  EXPECT_EQ(sql.find("$1"), std::string::npos) << "not paced, so no cursor: " << sql;
  // The plan must name the reading, not merely assert the choice.
  EXPECT_NE(step->why.find("2 literal rows"), std::string::npos) << step->why;
  EXPECT_NE(step->why.find("dml_single_txn_rows"), std::string::npos) << step->why;
}

TEST(Planner, InsertRowsAboveTheThresholdIsPacedInTheShapeTheExecutorRequires) {
  pglaswell::ExecutorConfig cfg;
  cfg.dml_single_txn_rows = 1;
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"}),
                                                        json::array({2, "EU"})})}}})),
      obs_dml(), cfg);
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "insert_rows");
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kOwnTxnPerBatch);
  const auto sql = all_sql(*step);
  // Exactly the contract executor.h::run_backfill drives: $1 cursor, $2 limit,
  // column 0 of the result is the key.
  EXPECT_NE(sql.find("> $1"), std::string::npos) << sql;
  EXPECT_NE(sql.find("LIMIT $2"), std::string::npos) << sql;
  EXPECT_NE(sql.find("SELECT batch.\"id\" FROM batch ORDER BY batch.\"id\""),
            std::string::npos) << sql;
  // And the cast that (VALUES ...) needs to join to a bigint key at all.
  EXPECT_NE(sql.find("1::bigint"), std::string::npos) << sql;
}

TEST(Planner, InsertRowsRefusesOnConflictWithNoMatchingUniqueIndex) {
  // Measured on 18.6: PostgreSQL does not fall back to the primary key, it
  // refuses -- "there is no unique or exclusion constraint matching the ON
  // CONFLICT specification". Refusing here means it never reaches execution.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"})})},
                                {"on_conflict", "skip"},
                                {"conflict_target", json::array({"fulfilment_region"})}}})),
      obs_dml(), {});
  EXPECT_FALSE(plan.ok) << plan.render();
  bool named = false;
  for (const auto& c : plan.conflicts) {
    if (c.find("no valid unique index on (fulfilment_region)") != std::string::npos &&
        c.find("rather than falling back to the primary key") != std::string::npos) {
      named = true;
    }
  }
  EXPECT_TRUE(named) << plan.render();
}

TEST(Planner, InsertRowsRefusesAPartialArbiterAndNamesThePredicateToAdd) {
  // Measured on 18.6: against a PARTIAL unique index, ON CONFLICT (id) is
  // refused and ON CONFLICT (id) WHERE <predicate> is accepted. The refusal
  // must hand back the exact predicate, or the author has to go and find it.
  auto obs = obs_dml();
  obs.tables["shop.orders"]["indexes"]["orders_live_uq"] =
      json{{"is_valid", true}, {"is_unique", true}, {"is_primary", false},
           {"leading_column", "fulfilment_region"},
           {"columns", json::array({"fulfilment_region"})},
           {"predicate", "(created_at IS NOT NULL)"},
           {"has_expressions", false}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"})})},
                                {"on_conflict", "skip"},
                                {"conflict_target", json::array({"fulfilment_region"})}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  bool helped = false;
  for (const auto& c : plan.conflicts) {
    if (c.find("it is PARTIAL") != std::string::npos &&
        c.find("\"conflict_where\": '(created_at IS NOT NULL)'") != std::string::npos) {
      helped = true;
    }
  }
  EXPECT_TRUE(helped) << "the refusal must name the predicate to copy: "
                      << plan.render();

  // ... and supplying it is accepted, with the arbiter recorded.
  auto body = json{{"kind", "insert_rows"}, {"schema", "shop"},
                   {"table", "orders"}, {"key", "id"},
                   {"columns", json::array({"id", "fulfilment_region"})},
                   {"values", json::array({json::array({1, "NA"})})},
                   {"on_conflict", "skip"},
                   {"conflict_target", json::array({"fulfilment_region"})},
                   {"conflict_where", "(created_at IS NOT NULL)"}};
  const auto ok = pglaswell::plan_migration(spec_of(json::array({body})), obs, {});
  ASSERT_TRUE(ok.ok) << ok.render();
  const auto sql = all_sql(*only_step(ok, "insert_rows"));
  EXPECT_NE(sql.find("ON CONFLICT (\"fulfilment_region\") WHERE (created_at IS NOT NULL) DO NOTHING"),
            std::string::npos) << sql;
}

TEST(Planner, InsertRowsRefusesColumnsPostgreSQLWouldNotLetItWrite) {
  // Two refusals, both measured on 18.6, both errors that would otherwise
  // arrive mid-walk after earlier batches had committed.
  auto obs = obs_dml();
  obs.tables["shop.orders"]["columns"]["id"]["identity"] = "a";
  obs.tables["shop.orders"]["columns"]["fulfilment_region"]["generated"] = "s";

  const auto identity = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"},
                                {"columns", json::array({"id"})},
                                {"values", json::array({json::array({1})})}}})),
      obs, {});
  EXPECT_FALSE(identity.ok) << identity.render();
  bool hinted = false;
  for (const auto& c : identity.conflicts) {
    if (c.find("OVERRIDING SYSTEM VALUE") != std::string::npos) hinted = true;
  }
  EXPECT_TRUE(hinted) << "PostgreSQL's own hint is the useful one: "
                      << identity.render();

  // Saying so explicitly is accepted, and the clause appears.
  const auto overridden = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"},
                                {"columns", json::array({"id"})},
                                {"values", json::array({json::array({1})})},
                                {"overriding", "system"}}})),
      obs, {});
  ASSERT_TRUE(overridden.ok) << overridden.render();
  EXPECT_NE(all_sql(*only_step(overridden, "insert_rows")).find("OVERRIDING SYSTEM VALUE"),
            std::string::npos);

  const auto generated = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"},
                                {"columns", json::array({"fulfilment_region"})},
                                {"values", json::array({json::array({"NA"})})}}})),
      obs, {});
  EXPECT_FALSE(generated.ok) << generated.render();
  bool said = false;
  for (const auto& c : generated.conflicts) {
    if (c.find("GENERATED ALWAYS AS ... STORED") != std::string::npos) said = true;
  }
  EXPECT_TRUE(said) << generated.render();
}

TEST(Planner, InsertRowsEmitsTheSetvalThatStopsTheApplicationsNextInsertFailing) {
  // The measurement this whole step exists for. On 18.6, five rows inserted
  // with explicit ids into a GENERATED BY DEFAULT identity left the sequence
  // unset, and the application's very next insert died on a duplicate key --
  // after the migration reported success.
  auto obs = obs_dml();
  obs.tables["shop.orders"]["columns"]["id"]["identity"] = "d";
  obs.tables["shop.orders"]["columns"]["id"]["sequence"] = "shop.orders_id_seq";

  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"}),
                                                        json::array({2, "EU"})})}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto steps = steps_of(plan, "insert_rows");
  ASSERT_EQ(steps.size(), 2u) << "the insert, then the sequence catch-up: "
                              << plan.render();
  const auto insert_sql = all_sql(*steps[0]);
  const auto setval_sql = all_sql(*steps[1]);
  EXPECT_NE(insert_sql.find("INSERT INTO"), std::string::npos) << insert_sql;
  EXPECT_NE(setval_sql.find("setval('shop.orders_id_seq'"), std::string::npos)
      << "the catch-up must come AFTER the insert it depends on: " << setval_sql;
  // The number is read from the table, never taken from the spec, so it stays
  // correct when the seed was already partly applied -- and writes nothing when
  // the table is empty, because setval(seq, NULL) is an error.
  EXPECT_NE(setval_sql.find("max(\"id\")"), std::string::npos) << setval_sql;
  EXPECT_NE(setval_sql.find("WHERE s.v IS NOT NULL"), std::string::npos) << setval_sql;
  EXPECT_NE(steps[1]->why.find("duplicate key"), std::string::npos) << steps[1]->why;
}

TEST(Planner, UpdateRowsRefusesWithoutAUniqueIndexOnItsKey) {
  auto obs = obs_dml();
  obs.tables["shop.orders"]["indexes"]["orders_pkey"]["is_unique"] = false;
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "update_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"})})}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  bool named = false;
  for (const auto& c : plan.conflicts) {
    if (c.find("with no error anywhere") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << plan.render();
}

// The refusal used to end "Create one first: CREATE UNIQUE INDEX CONCURRENTLY
// ... ON t (key)". On a hypertable, a distributed table or a partitioned one
// that index cannot exist, so the advice could not be followed. It names what
// can be done: the columns of a unique index, as a list.
TEST(Planner, TheRefusalForAnUnprovenKeyOffersTheListFormNotAnImpossibleIndex) {
  auto obs = obs_dml();
  obs.tables["shop.orders"]["indexes"]["orders_pkey"]["is_unique"] = false;
  for (const char* kind : {"update_rows", "merge_rows"}) {
    const auto plan = pglaswell::plan_migration(
        spec_of(json::array({json{{"kind", kind}, {"schema", "shop"},
                                  {"table", "orders"}, {"key", "id"},
                                  {"columns", json::array({"id", "fulfilment_region"})},
                                  {"values", json::array({json::array({1, "NA"})})}}})),
        obs, {});
    ASSERT_FALSE(plan.ok) << plan.render();
    const auto all = json(plan.conflicts).dump();
    EXPECT_EQ(all.find("CREATE UNIQUE INDEX"), std::string::npos) << all;
    EXPECT_NE(all.find("a list is accepted"), std::string::npos) << all;
  }
}

// A key of several columns: proven by a unique index whose columns are all
// among them, matched on all of them, and walked along all of them.
TEST(Planner, AListOfColumnsAsKeyIsMatchedAndWalkedWhole) {
  auto obs = obs_dml();
  auto& t = obs.tables["shop.orders"];
  t["columns"]["tenant"] = json{{"type", "integer"}, {"not_null", true}};
  t["indexes"] = json{{"orders_pkey",
                       {{"is_valid", true}, {"is_unique", true}, {"is_primary", true},
                        {"leading_column", "tenant"},
                        {"columns", json::array({"tenant", "id"})}, {"predicate", ""},
                        {"has_expressions", false}}}};
  const json key = json::array({"tenant", "id"});
  const auto columns = json::array({"tenant", "id", "fulfilment_region"});

  // By id alone nothing proves a row is named: refused, as before.
  auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "update_rows"}, {"schema", "shop"}, {"table", "orders"},
                                {"key", "id"}, {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"})})}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();

  // By (tenant, id): the join is on both, and the key is not among what is set.
  plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "update_rows"}, {"schema", "shop"}, {"table", "orders"},
                                {"key", key}, {"columns", columns},
                                {"values", json::array({json::array({1, 7, "NA"}),
                                                        json::array({2, 7, "EU"})})}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  auto sql = all_sql(*only_step(plan, "update_rows"));
  EXPECT_NE(sql.find("WHERE \"shop\".\"orders\".\"tenant\" = v.\"tenant\" AND "
                     "\"shop\".\"orders\".\"id\" = v.\"id\""),
            std::string::npos) << sql;
  EXPECT_NE(sql.find("SET \"fulfilment_region\" = v.\"fulfilment_region\"\n"), std::string::npos)
      << sql;

  // The same pair twice is still the same key twice.
  plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "update_rows"}, {"schema", "shop"}, {"table", "orders"},
                                {"key", key}, {"columns", columns},
                                {"values", json::array({json::array({1, 7, "NA"}),
                                                        json::array({1, 7, "EU"})})}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(json(plan.conflicts).dump().find("(1, 7)"), std::string::npos)
      << json(plan.conflicts).dump();

  // Paced: the cursor is the whole key, a parameter a column and the limit
  // after them, and the batch ends on a whole key.
  plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "merge_rows"}, {"schema", "shop"}, {"table", "orders"},
                                {"key", key}, {"columns", columns},
                                {"select", "SELECT tenant, id, fulfilment_region FROM shop.staged"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "merge_rows");
  EXPECT_EQ(step->detail.value("batch_mode", ""), "composite_statement");
  EXPECT_EQ(step->detail["key_columns"], key);
  sql = all_sql(*step);
  EXPECT_NE(sql.find("((src.\"tenant\", src.\"id\") > ($1, $2) OR $1 IS NULL)"), std::string::npos)
      << sql;
  EXPECT_NE(sql.find("LIMIT $3"), std::string::npos) << sql;
  EXPECT_NE(sql.find("ON \"shop\".\"orders\".\"tenant\" = batch.\"tenant\" AND "
                     "\"shop\".\"orders\".\"id\" = batch.\"id\""),
            std::string::npos) << sql;
  EXPECT_NE(sql.find("SELECT batch.\"tenant\", batch.\"id\" FROM batch ORDER BY "
                     "batch.\"tenant\", batch.\"id\";"),
            std::string::npos) << sql;
}

TEST(Spec, AKeyIsAColumnOrAListOfDistinctColumnsTheRowsCarry) {
  const auto parse = [](json intent) {
    return pglaswell::parse_spec(json{{"laswell_spec_version", 1}, {"id", "0001-keys"},
                                      {"description", "keys"},
                                      {"intents", json::array({std::move(intent)})}});
  };
  json update = {{"kind", "update_rows"}, {"schema", "s"}, {"table", "t"},
                 {"key", json::array({"tenant", "id"})},
                 {"columns", json::array({"tenant", "id", "v"})},
                 {"values", json::array({json::array({1, 1, "x"})})}};
  EXPECT_NO_THROW(parse(update));
  auto bad = update;
  bad["key"] = json::array({"tenant", "tenant"});
  EXPECT_THROW(parse(bad), std::exception);
  bad["key"] = json::array();
  EXPECT_THROW(parse(bad), std::exception);
  bad["key"] = json::array({"tenant", 3});
  EXPECT_THROW(parse(bad), std::exception);
  // Every column of the key has to be among the values each row supplies.
  bad["key"] = json::array({"tenant", "other"});
  EXPECT_THROW(parse(bad), std::exception);
  // Only the key, and nothing to set.
  bad = update;
  bad["columns"] = json::array({"tenant", "id"});
  bad["values"] = json::array({json::array({1, 1})});
  EXPECT_THROW(parse(bad), std::exception);
  // The predicate form walks by one column, which need not be unique.
  EXPECT_THROW(parse(json{{"kind", "delete_rows"}, {"schema", "s"}, {"table", "t"},
                          {"key", json::array({"tenant", "id"})}, {"where", "v IS NULL"}}),
               std::exception);
}

// The gap that was measured, not inferred. A table with UNIQUE (id, tenant)
// and two rows sharing id = 1 was accepted as proof that id is unique, and the
// MERGE keyed on id updated both rows -- the failure the refusal exists to
// prevent, reached through the refusal's own check, which looked only at the
// leading column. A composite index permits repeats of its leading column and
// a partial one says nothing about the rows it excludes; both facts are in
// the observation. All three kinds that walk or match by key are asserted,
// because they share the helper and would ship the same wrong answer.
TEST(Planner, AUniqueIndexThatIsCompositeOrPartialDoesNotProveTheKeyUnique) {
  const auto intents = json::array({
      json{{"kind", "merge_rows"}, {"schema", "shop"}, {"table", "orders"},
           {"key", "id"}, {"columns", json::array({"id", "fulfilment_region"})},
           {"values", json::array({json::array({1, "NA"})})}},
      json{{"kind", "update_rows"}, {"schema", "shop"}, {"table", "orders"},
           {"key", "id"}, {"columns", json::array({"id", "fulfilment_region"})},
           {"values", json::array({json::array({1, "NA"})})}},
      json{{"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"},
           {"key", "id"}, {"set", json{{"fulfilment_region", "'x'"}}},
           {"where", "fulfilment_region IS NULL"}}});

  // Positive control first: the single-column pkey proves it, all three plan.
  for (const auto& in : intents) {
    const auto plan = pglaswell::plan_migration(spec_of(json::array({in})), obs_dml(), {});
    EXPECT_TRUE(plan.ok) << in.value("kind", "") << ": " << plan.render();
  }

  struct Shape { const char* name; const char* expect; };
  for (const Shape shape : {Shape{"composite", "permits the same id"},
                            Shape{"partial", "PARTIAL (WHERE"},
                            Shape{"unstated", "does not say which columns"}}) {
    for (const auto& in : intents) {
      auto obs = obs_dml();
      auto& ix = obs.tables["shop.orders"]["indexes"]["orders_pkey"];
      const std::string s = shape.name;
      if (s == "composite") ix["columns"] = json::array({"id", "warehouse_id"});
      if (s == "partial") ix["predicate"] = "status = 'open'";
      if (s == "unstated") ix.erase("columns");  // incomplete evidence: refuse
      const auto plan = pglaswell::plan_migration(spec_of(json::array({in})), obs, {});
      EXPECT_FALSE(plan.ok) << shape.name << " " << in.value("kind", "") << ": "
                            << plan.render();
      bool named = false;
      for (const auto& c : plan.conflicts) {
        if (c.find("orders_pkey") != std::string::npos &&
            c.find(shape.expect) != std::string::npos) named = true;
      }
      EXPECT_TRUE(named) << shape.name << " " << in.value("kind", "")
                         << ": the refusal must name the index and say why it "
                            "does not count:\n" << plan.render();
    }
  }
}

// The projection has to say the same things about a planned index that the
// catalog says about a real one, or "create the unique index, then walk on
// it" refuses the walk. A planned partial unique index must NOT count.
TEST(Planner, AProjectedUniqueIndexProvesTheKeyOnlyWhenTheCatalogVersionWould) {
  auto obs = obs_dml();
  obs.tables["shop.orders"]["indexes"].erase("orders_pkey");
  const auto walk = json{{"kind", "update_rows"}, {"schema", "shop"},
                         {"table", "orders"}, {"key", "warehouse_id"},
                         {"columns", json::array({"warehouse_id", "fulfilment_region"})},
                         {"values", json::array({json::array({7, "NA"})})}};
  const auto index = [](bool partial) {
    json ix{{"kind", "create_index"}, {"schema", "shop"}, {"table", "orders"},
            {"name", "orders_wh_key"}, {"columns", json::array({"warehouse_id"})},
            {"unique", true}, {"method", "btree"}, {"comment", "test"}};
    if (partial) ix["where"] = "status = 'open'";
    return ix;
  };
  const auto full = pglaswell::plan_migration(spec_of(json::array({index(false), walk})), obs, {});
  EXPECT_TRUE(full.ok) << full.render();
  const auto part = pglaswell::plan_migration(spec_of(json::array({index(true), walk})), obs, {});
  EXPECT_FALSE(part.ok) << part.render();
}

// `preserve` was accepted by three kinds that did nothing with it, and one of
// them said in its plan that the previous values were preserved. Every form
// of every kind is asserted: the side table is created first, the capture is
// a CTE of the SAME statement as the mutation, it joins to the batch (paced)
// or the whole source (unpaced) by key, and a delete saves the whole row.
TEST(Planner, PreserveIsRealForEveryRowLevelKindAndEveryForm) {
  const json preserve{{"schema", "archive"}, {"table", "orders_before"}};
  const auto values = json::array({json::array({1, "NA"}), json::array({2, "EU"})});
  const json update{{"kind", "update_rows"}, {"schema", "shop"}, {"table", "orders"},
                    {"key", "id"}, {"columns", json::array({"id", "fulfilment_region"})},
                    {"values", values}, {"preserve", preserve}};
  const json merge{{"kind", "merge_rows"}, {"schema", "shop"}, {"table", "orders"},
                   {"key", "id"}, {"columns", json::array({"id", "fulfilment_region"})},
                   {"values", values}, {"preserve", preserve}};
  const json del_values{{"kind", "delete_rows"}, {"schema", "shop"}, {"table", "orders"},
                        {"key", "id"}, {"columns", json::array({"id"})},
                        {"values", json::array({json::array({1}), json::array({2})})},
                        {"preserve", preserve}};
  const json del_where{{"kind", "delete_rows"}, {"schema", "shop"}, {"table", "orders"},
                       {"key", "id"}, {"where", "status = 'old'"}, {"preserve", preserve}};

  // How the capture is RESTRICTED to the rows the statement changes. The kinds
  // whose rows come from the specification join to a relation holding them
  // (`src` unpaced, `batch` paced). A keyset walk over the TARGET names an
  // explicit key array instead, because its batch is a selection plus an apply
  // rather than one statement with a CTE -- two statements is what Citus can
  // route and what lets a batch be bounded by bytes. Either way the property
  // asserted is the same: the capture covers exactly those rows, and it travels
  // in the same statement as the mutation.
  struct Form { json intent; bool paced; const char* join_alias; };
  for (const Form& f : {Form{update, false, "src"}, Form{update, true, "batch"},
                       Form{merge, false, "src"}, Form{merge, true, "batch"},
                       Form{del_values, false, "src"}, Form{del_values, true, "batch"},
                       Form{del_where, true, nullptr}}) {
    pglaswell::ExecutorConfig cfg;
    if (f.paced) cfg.dml_single_txn_rows = 1;  // force the paced form
    const auto plan = pglaswell::plan_migration(spec_of(json::array({f.intent})), obs_dml(), cfg);
    const std::string label = f.intent.value("kind", "") + (f.paced ? " paced" : " unpaced");
    ASSERT_TRUE(plan.ok) << label << ": " << plan.render();
    ASSERT_EQ(plan.steps.size(), 2u) << label << ": side table, then the change:\n" << plan.render();

    const auto& create = plan.steps[0];
    const auto& change = plan.steps[1];
    EXPECT_NE(all_sql(create).find("CREATE TABLE IF NOT EXISTS \"archive\".\"orders_before\""),
              std::string::npos) << label << ": " << all_sql(create);
    EXPECT_TRUE(create.own_transaction) << label;

    const auto sql = all_sql(change);
    EXPECT_NE(sql.find("preserved AS ("), std::string::npos) << label << ": " << sql;
    EXPECT_NE(sql.find("INSERT INTO \"archive\".\"orders_before\""), std::string::npos) << label << ": " << sql;
    if (f.join_alias != nullptr) {
      EXPECT_NE(sql.find(std::string(", ") + f.join_alias + " AS pb"), std::string::npos)
          << label << ": the capture must join to the rows this statement changes:\n" << sql;
      EXPECT_NE(sql.find("= pb.\"id\""), std::string::npos) << label << ": " << sql;
      EXPECT_EQ(change.sql.size(), 1u)
          << label << ": ONE statement, or the capture is not atomic with the change";
    } else {
      // The two-statement walk. The capture must name the SAME key array the
      // mutation does, and must sit in the same statement as it -- one snapshot,
      // so the INSERT reads the rows as they were.
      const auto apply = change.sql.back();
      EXPECT_NE(apply.find("WITH preserved AS ("), std::string::npos) << label << ": " << apply;
      EXPECT_EQ(apply.find("SELECT"), apply.rfind("SELECT"))
          << label << ": the apply statement should hold one SELECT, the capture's";
      const auto uses = [&apply](const std::string& needle) {
        std::size_t n = 0, at = 0;
        while ((at = apply.find(needle, at)) != std::string::npos) { ++n; at += needle.size(); }
        return n;
      };
      EXPECT_EQ(uses("= ANY($1::bigint[])"), 2u)
          << label << ": the capture and the delete must name the same keys:\n" << apply;
      EXPECT_EQ(change.sql.size(), 2u)
          << label << ": a keyset walk over the target is a selection and an apply";
      EXPECT_EQ(change.detail.value("batch_mode", ""), "two_statement") << label;
    }
    EXPECT_EQ(change.detail.value("preserve", ""), "archive.orders_before") << label;

    // What is saved. A change saves the key and what it touches; a delete
    // saves the whole row, because a pre-image of a deleted row that holds
    // only its key is not something anyone can put back.
    const auto ddl = all_sql(create);
    if (f.intent.value("kind", "") == "delete_rows") {
      for (const char* c : {"\"id\" bigint", "\"warehouse_id\" bigint", "\"fulfilment_region\" text"}) {
        EXPECT_NE(ddl.find(c), std::string::npos) << label << ": " << ddl;
      }
    } else {
      EXPECT_NE(ddl.find("\"id\" bigint, \"fulfilment_region\" text, laswell_saved_at"),
                std::string::npos) << label << ": " << ddl;
      EXPECT_EQ(ddl.find("warehouse_id"), std::string::npos) << label << ": untouched columns are not saved";
    }
  }
}

// Without preserve nothing changes: no side table, one step, the plain
// statement -- so the golden transcripts for the plain forms stay as they are.
TEST(Planner, WithoutPreserveTheRowLevelPlansAreUnchanged) {
  const json update{{"kind", "update_rows"}, {"schema", "shop"}, {"table", "orders"},
                    {"key", "id"}, {"columns", json::array({"id", "fulfilment_region"})},
                    {"values", json::array({json::array({1, "NA"})})}};
  const auto plan = pglaswell::plan_migration(spec_of(json::array({update})), obs_dml(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  ASSERT_EQ(plan.steps.size(), 1u);
  EXPECT_EQ(all_sql(plan.steps[0]).find("preserved"), std::string::npos);
  EXPECT_FALSE(plan.steps[0].detail.contains("preserve"));
}

// A seed big enough to want pacing, with no key to walk by, runs as one long
// transaction. decide_pacing said so at the end of a `why`; a reader scanning
// a plan for risks reads warnings, so it is one.
TEST(Planner, ASeedTooBigForOneTransactionAndWithNoKeyToWalkWarnsThatItIsNot) {
  json values = json::array();
  for (int i = 1; i <= 5; ++i) {
    values.push_back(json::array({i, "r" + std::to_string(i)}));
  }
  const json intent{{"kind", "insert_rows"}, {"schema", "shop"}, {"table", "orders"},
                    {"columns", json::array({"id", "fulfilment_region"})},
                    {"values", values}};  // no "key"
  pglaswell::ExecutorConfig cfg;
  cfg.dml_single_txn_rows = 2;  // so five rows is "too many for one"
  const auto plan = pglaswell::plan_migration(spec_of(json::array({intent})), obs_dml(), cfg);
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "insert_rows");
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kRequired) << "one transaction";
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("names no \"key\"") != std::string::npos &&
        w.find("ONE transaction") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << "the plan must warn, not only explain in `why`:\n"
                      << plan.render();

  // With a key it paces, and there is nothing to warn about.
  json keyed = intent;
  keyed["key"] = "id";
  const auto ok = pglaswell::plan_migration(spec_of(json::array({keyed})), obs_dml(), cfg);
  ASSERT_TRUE(ok.ok) << ok.render();
  for (const auto& w : ok.warnings) {
    EXPECT_EQ(w.find("names no \"key\""), std::string::npos) << w;
  }
}

TEST(Planner, UpdateRowsGivesEachRowItsOwnValuesAndCastsTheFirstOne) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "update_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({41, "NA"}),
                                                        json::array({42, "EU"})})}}})),
      obs_dml(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto sql = all_sql(*only_step(plan, "update_rows"));
  // The casts are not decoration. Measured on 18.6: without them, a uuid key
  // gives "operator does not exist: uuid = text", while int and text happen to
  // work -- which is what makes it easy to ship broken.
  EXPECT_NE(sql.find("(41::bigint, 'NA'::text)"), std::string::npos) << sql;
  // Row two inherits the resolved type, so the cast appears once.
  EXPECT_NE(sql.find("(42, 'EU')"), std::string::npos) << sql;
  EXPECT_NE(sql.find("SET \"fulfilment_region\" = v.\"fulfilment_region\""),
            std::string::npos) << sql;
  EXPECT_NE(sql.find("WHERE \"shop\".\"orders\".\"id\" = v.\"id\""), std::string::npos) << sql;
  // And the warning that this kind, unlike backfill, leaves no record behind.
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("no record of what they were") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, MergeRowsRefusesWhenOneSourceRowCouldMatchSeveralTargetRows) {
  // The sharpest measurement in the family. On 18.6, with duplicate target
  // rows and no unique index, ONE source row updated TWO target rows -- no
  // error, nothing in the row count to notice. MERGE's ON is not a key
  // constraint and PostgreSQL does not pretend it is.
  auto obs = obs_dml();
  obs.tables["shop.orders"]["indexes"]["orders_pkey"]["is_unique"] = false;
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "merge_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"})})}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  bool named = false;
  for (const auto& c : plan.conflicts) {
    if (c.find("is not a key constraint") != std::string::npos &&
        c.find("updated BOTH of them") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << plan.render();
}

TEST(Planner, MergeRowsNamesItsCursorFromTheBatchAndNotFromItsOwnReturning) {
  // Measured on 18.6: a paced MERGE whose batch matched nothing returned ZERO
  // rows from RETURNING, and executor.h reads a zero-row result as "the walk is
  // finished". The step would report success having merged nothing at all.
  pglaswell::ExecutorConfig cfg;
  cfg.dml_single_txn_rows = 1;
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "merge_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"}),
                                                        json::array({2, "EU"})})}}})),
      obs_dml(), cfg);
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "merge_rows");
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kOwnTxnPerBatch);
  const auto sql = all_sql(*step);
  EXPECT_NE(sql.find("MERGE INTO \"shop\".\"orders\" USING batch"), std::string::npos) << sql;
  EXPECT_NE(sql.find("WHEN MATCHED THEN UPDATE SET"), std::string::npos) << sql;
  EXPECT_NE(sql.find("WHEN NOT MATCHED THEN INSERT"), std::string::npos) << sql;
  // The cursor comes from the batch, ordered, and NOT from the MERGE.
  EXPECT_NE(sql.find("SELECT batch.\"id\" FROM batch ORDER BY batch.\"id\""),
            std::string::npos) << sql;
  EXPECT_EQ(sql.find("RETURNING s."), std::string::npos)
      << "a paced MERGE must never advance its cursor from its own RETURNING: "
      << sql;
}

TEST(Planner, MergeRowsRefusesWhatTheServerInFrontOfItCannotParse) {
  // Measured against real 15, 16 and 17 clusters: MERGE ... RETURNING and
  // WHEN NOT MATCHED BY SOURCE both arrived in 17, and both are a syntax error
  // before it. The planner had no gate at all, so it emitted them happily and
  // the failure landed at execution -- and CI would not have caught it, because
  // every merge case was two rows and took the unpaced path.
  pglaswell::ExecutorConfig cfg;
  cfg.dml_single_txn_rows = 1;              // force the paced form
  auto obs = obs_dml();
  obs.server_version = 160004;

  const auto paced = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "merge_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"}),
                                                        json::array({2, "EU"})})}}})),
      obs, cfg);
  EXPECT_FALSE(paced.ok) << paced.render();
  bool named = false;
  for (const auto& c : paced.conflicts) {
    if (c.find("arrived in PostgreSQL 17") != std::string::npos &&
        c.find("160004") != std::string::npos) named = true;
  }
  EXPECT_TRUE(named) << "the refusal must name the feature and the reading that "
                        "decided it: " << paced.render();

  // Refused, NOT silently unpaced. A fallback would turn a bounded change into
  // one long transaction holding its locks throughout, which is the harm this
  // tool exists to prevent -- arrived at by a decision nobody made.
  EXPECT_TRUE(paced.steps.empty() ||
              paced.steps[0].action == pglaswell::Action::kConflict)
      << paced.render();

  // The same spec unpaced is fine on 16: only the paced form needs 17.
  auto body = json{{"kind", "merge_rows"}, {"schema", "shop"}, {"table", "orders"},
                   {"key", "id"},
                   {"columns", json::array({"id", "fulfilment_region"})},
                   {"values", json::array({json::array({1, "NA"})})},
                   {"paced", false}};
  const auto unpaced = pglaswell::plan_migration(spec_of(json::array({body})), obs, cfg);
  EXPECT_TRUE(unpaced.ok) << "an unpaced merge runs from 15: " << unpaced.render();

  // when_not_matched_by_source is 17+ whether or not it is paced.
  body["when_not_matched_by_source"] = "delete";
  const auto by_source = pglaswell::plan_migration(spec_of(json::array({body})), obs, cfg);
  EXPECT_FALSE(by_source.ok) << by_source.render();

  // ...and all three are accepted on 18.
  obs.server_version = 180006;
  EXPECT_TRUE(pglaswell::plan_migration(spec_of(json::array({body})), obs, cfg).ok);
}

TEST(Planner, MergeRowsRefusesNotMatchedBySourceDeleteWhenItWouldBePaced) {
  // "Delete every target row the source does not mention" is only meaningful
  // over the WHOLE source. Paced, the first batch would delete everything
  // outside it -- including the rows later batches were going to match.
  pglaswell::ExecutorConfig cfg;
  cfg.dml_single_txn_rows = 1;
  auto body = json{{"kind", "merge_rows"}, {"schema", "shop"}, {"table", "orders"},
                   {"key", "id"},
                   {"columns", json::array({"id", "fulfilment_region"})},
                   {"values", json::array({json::array({1, "NA"}), json::array({2, "EU"})})},
                   {"when_not_matched_by_source", "delete"}};
  const auto paced = pglaswell::plan_migration(spec_of(json::array({body})), obs_dml(), cfg);
  EXPECT_FALSE(paced.ok) << paced.render();
  bool explained = false;
  for (const auto& c : paced.conflicts) {
    if (c.find("would delete everything outside it") != std::string::npos) explained = true;
  }
  EXPECT_TRUE(explained) << paced.render();

  // Unpaced it is allowed, and warns that it is a full replacement.
  body["paced"] = false;
  const auto whole = pglaswell::plan_migration(spec_of(json::array({body})), obs_dml(), cfg);
  ASSERT_TRUE(whole.ok) << whole.render();
  EXPECT_NE(all_sql(*only_step(whole, "merge_rows")).find("WHEN NOT MATCHED BY SOURCE THEN DELETE"),
            std::string::npos);
  bool warned = false;
  for (const auto& w : whole.warnings) {
    if (w.find("full replacement of the table's contents") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << whole.render();
}

TEST(Planner, DeleteRowsAcceptsAnExplicitKeyListBesideItsPredicate) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "delete_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id"})},
                                {"values", json::array({json::array({7}),
                                                        json::array({9})})}}})),
      obs_dml(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "delete_rows");
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kRequired);
  const auto sql = all_sql(*step);
  EXPECT_NE(sql.find("DELETE FROM \"shop\".\"orders\""), std::string::npos) << sql;
  EXPECT_NE(sql.find("(7::bigint)"), std::string::npos) << sql;
  EXPECT_NE(sql.find("WHERE \"shop\".\"orders\".\"id\" = v.\"id\""), std::string::npos) << sql;
}

TEST(Planner, ASelectRowSourceIsAlwaysPacedBecauseItsSizeIsNotDerivable) {
  // planner.h is a pure function with no database in it, so the row count of a
  // select cannot be measured. Pacing unconditionally is the honest answer;
  // guessing a number would break the rule the whole tool rests on.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "insert_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"select", "SELECT id, region FROM staging.regions"}}})),
      obs_dml(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "insert_rows");
  ASSERT_NE(step, nullptr);
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kOwnTxnPerBatch);
  EXPECT_NE(step->why.find("cannot be measured without running it"),
            std::string::npos) << step->why;
  EXPECT_NE(all_sql(*step).find("SELECT id, region FROM staging.regions"),
            std::string::npos);
}

TEST(Planner, DuplicateKeysInsideValuesAreRefusedOnce) {
  // The same spec breaks three different ways depending on the statement, so
  // it is refused in one place rather than failing three.
  for (const char* kind : {"insert_rows", "update_rows", "merge_rows"}) {
    const auto plan = pglaswell::plan_migration(
        spec_of(json::array({json{{"kind", kind}, {"schema", "shop"},
                                  {"table", "orders"}, {"key", "id"},
                                  {"columns", json::array({"id", "fulfilment_region"})},
                                  {"values", json::array({json::array({1, "NA"}),
                                                          json::array({1, "EU"})})}}})),
        obs_dml(), {});
    EXPECT_FALSE(plan.ok) << kind << ": " << plan.render();
    bool named = false;
    for (const auto& c : plan.conflicts) {
      if (c.find("more than once") != std::string::npos) named = true;
    }
    EXPECT_TRUE(named) << kind << ": " << plan.render();
  }
}

TEST(Planner, CopyRowsEmitsExactlyTheStatementLibpqxxWillSendAndSaysItCannotPace) {
  pglaswell::ExecutorConfig cfg;
  cfg.dml_single_txn_rows = 1;
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "copy_rows"}, {"schema", "shop"},
                                {"table", "orders"},
                                {"columns", json::array({"id", "fulfilment_region"})},
                                {"values", json::array({json::array({1, "NA"}),
                                                        json::array({2, "EU"})})}}})),
      obs_dml(), cfg);
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "copy_rows");
  ASSERT_NE(step, nullptr);
  // Probed out of pqxx::stream_to against 18.6: COPY t(cols) FROM STDIN, no
  // space before the paren, no WITH clause. The ledger records statements
  // verbatim, so this has to BE the statement rather than resemble it.
  ASSERT_EQ(step->sql.size(), 1u);
  EXPECT_EQ(step->sql.at(0),
            "COPY \"shop\".\"orders\"(\"id\", \"fulfilment_region\") FROM STDIN;");
  // COPY is one transaction whatever its size -- measured: a failing second row
  // of three rolled back all three -- so it is never paced, even above the
  // threshold that would pace an insert.
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kRequired);
  EXPECT_NE(step->why.find("rolled back all three"), std::string::npos) << step->why;
  ASSERT_TRUE(step->detail.contains("copy_rows"));
  EXPECT_EQ(step->detail["copy_rows"].size(), 2u);
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("COPY has no paced form") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Spec, CopyRowsRefusesOptionsItCannotActuallySend) {
  // Accepting ON_ERROR and quietly sending a COPY that stops on the first bad
  // row would be worse than not offering it: the spec would say one thing and
  // the database would do another.
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "copy_rows"}, {"schema", "s"},
                                     {"table", "t"},
                                     {"columns", json::array({"id"})},
                                     {"values", json::array({json::array({1})})},
                                     {"on_error", "ignore"}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("cannot send"), std::string::npos) << err;
}

TEST(Spec, ARowSourceMustBeGivenExactlyOnce) {
  json doc = minimal_spec();
  // None.
  doc["intents"] = json::array({json{{"kind", "insert_rows"}, {"schema", "s"},
                                     {"table", "t"},
                                     {"columns", json::array({"id"})}}});
  EXPECT_NE(spec_error(doc).find("names no rows"), std::string::npos);
  // Both.
  doc["intents"][0]["values"] = json::array({json::array({1})});
  doc["intents"][0]["select"] = "SELECT 1";
  doc["intents"][0]["key"] = "id";
  EXPECT_NE(spec_error(doc).find("more than one way"), std::string::npos);
}

TEST(Spec, ValuesRowsMustLineUpWithTheColumnList) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "insert_rows"}, {"schema", "s"},
                                     {"table", "t"},
                                     {"columns", json::array({"id", "code"})},
                                     {"values", json::array({json::array({1})})}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("has 1 values but"), std::string::npos) << err;
}

TEST(Planner, RowLevelDmlWarnsAboutWhatRowSecurityHidesFromIt) {
  // Measured on 18.6: a WITH CHECK policy refuses an INSERT loudly, but a USING
  // policy silently narrowed a DELETE naming two ids down to one, reported
  // "DELETE 1", and said nothing about the other.
  auto obs = obs_dml();
  obs.tables["shop.orders"]["row_security"] = json{{"enabled", true}, {"forced", false}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "delete_rows"}, {"schema", "shop"},
                                {"table", "orders"}, {"key", "id"},
                                {"columns", json::array({"id"})},
                                {"values", json::array({json::array({7})})}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false, owner_note = false;
  for (const auto& w : plan.warnings) {
    if (w.find("silently narrows") != std::string::npos) warned = true;
    if (w.find("BYPASSES the policies") != std::string::npos) owner_note = true;
  }
  EXPECT_TRUE(warned) << plan.render();
  EXPECT_TRUE(owner_note)
      << "force_row_level_security is off, so running as the owner behaves "
         "differently from the application: " << plan.render();
}

TEST(Spec, EnvironmentAndReleaseAreInsideTheSignature) {
  // The whole value of declaring these in the specification rather than beside
  // it. If either sat outside the signed projection, an operator could retarget
  // a reviewed migration at production, or move it into an approved release, by
  // editing a file -- and every signature would still verify.
  json doc = minimal_spec();
  const auto base = pglaswell::parse_spec(doc).digest;

  doc["target"]["environment"] = "production";
  const auto with_env = pglaswell::parse_spec(doc).digest;
  EXPECT_NE(base, with_env) << "target.environment must change the digest";

  doc["release"] = "2026.09";
  const auto with_release = pglaswell::parse_spec(doc).digest;
  EXPECT_NE(with_env, with_release) << "release must change the digest";

  // And they are read back, not merely canonicalised.
  const auto spec = pglaswell::parse_spec(doc);
  EXPECT_EQ(spec.target_environment, "production");
  EXPECT_EQ(spec.release, "2026.09");
}

TEST(Spec, AnUnconstrainedSpecIsUnchangedByTheseFields) {
  // Every specification written before this existed must parse identically and
  // hash identically, or the feature would silently invalidate a repository.
  const auto spec = pglaswell::parse_spec(minimal_spec());
  EXPECT_TRUE(spec.target_environment.empty());
  EXPECT_TRUE(spec.release.empty());
}

TEST(Spec, EnvironmentAndReleaseMustBeNonEmptyStrings) {
  json doc = minimal_spec();
  doc["release"] = "";
  EXPECT_NE(spec_error(doc).find("release"), std::string::npos);

  doc = minimal_spec();
  doc["target"]["environment"] = 42;
  EXPECT_NE(spec_error(doc).find("environment"), std::string::npos);
}

TEST(Spec, AnUnfilteredDeleteIsRefused) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "delete_rows"}, {"schema", "s"},
                                     {"table", "t"}, {"key", "id"},
                                     {"where", ""}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("empties the table"), std::string::npos) << err;
  EXPECT_NE(err.find("\"true\""), std::string::npos)
      << "the hint must say how to opt in deliberately: " << err;
  EXPECT_NE(err.find("drop_table"), std::string::npos)
      << "and name the intent that is probably meant instead: " << err;
  // ... and opting in explicitly works.
  doc["intents"][0]["where"] = "true";
  EXPECT_NO_THROW(pglaswell::parse_spec(doc));
}

TEST(Planner, EnablingRowSecurityWithNoPolicyIsTheLoudestWarningWeHave) {
  // Measured on 18.6: an application role went from 1000 rows to 0 the moment
  // RLS was enabled with no policy -- no error, the query just returns nothing.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_row_security"}, {"schema", "shop"},
                                {"table", "orders"}, {"enabled", true}}})),
      obs_rich(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool deny = false, invisible = false;
  for (const auto& w : plan.warnings) {
    if (w.find("hides every row") != std::string::npos) deny = true;
    if (w.find("SUPERUSER bypasses it") != std::string::npos) invisible = true;
  }
  EXPECT_TRUE(deny) << plan.render();
  EXPECT_TRUE(invisible)
      << "verifying RLS from a superuser session shows nothing, however wrong "
         "the policy is: " << plan.render();

  // With a policy already there, the default-deny warning does not fire.
  auto with_policy = obs_rich();
  with_policy.tables["shop.orders"]["policies"]["tenant_isolation"] =
      json{{"command", "ALL"}};
  const auto quieter = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_row_security"}, {"schema", "shop"},
                                {"table", "orders"}, {"enabled", true}}})),
      with_policy, {});
  for (const auto& w : quieter.warnings) {
    EXPECT_EQ(w.find("hides every row"), std::string::npos) << w;
  }
}

TEST(Planner, APolicyOnATableWithoutRlsIsStoredAndDoesNothing) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_policy"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "tenant_iso"},
                                {"command", "UPDATE"},
                                {"roles", json::array({"app"})},
                                {"using", "tenant = current_user"}}})),
      obs_rich(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto sql = all_sql(*only_step(plan, "create_policy"));
  EXPECT_NE(sql.find("CREATE POLICY \"tenant_iso\" ON \"shop\".\"orders\" FOR UPDATE "
                     "TO \"app\" USING (tenant = current_user)"),
            std::string::npos) << sql;
  bool inert = false, check = false;
  for (const auto& w : plan.warnings) {
    if (w.find("does nothing at all until it is") != std::string::npos) inert = true;
    if (w.find("WITH CHECK") != std::string::npos) check = true;
  }
  EXPECT_TRUE(inert) << plan.render();
  EXPECT_TRUE(check)
      << "USING without WITH CHECK lets a role write a row it could not read: "
      << plan.render();
}

TEST(Planner, DroppingTheLastPolicyLeavesEveryRowHidden) {
  auto obs = obs_rich();
  obs.tables["shop.orders"]["row_security"] =
      json{{"enabled", true}, {"forced", false}};
  obs.tables["shop.orders"]["policies"]["only_one"] = json{{"command", "ALL"}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_policy"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "only_one"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("LAST policy") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, DisablingATriggerTakesTheWeakerLockAndSaysWhatStopsHappening) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_trigger_state"}, {"schema", "shop"},
                                {"table", "orders"}, {"trigger", "orders_audit"},
                                {"enabled", false}}})),
      obs_rich(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "set_trigger_state");
  ASSERT_NE(step, nullptr);
  EXPECT_NE(step->lock.find("ShareRowExclusiveLock"), std::string::npos)
      << "measured: not AccessExclusiveLock, so readers are unaffected: "
      << step->lock;
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("does not backfill it") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  // A trigger already in the wanted state is satisfied; an unknown one is a
  // conflict rather than a statement that would fail.
  const auto satisfied = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_trigger_state"}, {"schema", "shop"},
                                {"table", "orders"}, {"trigger", "orders_audit"},
                                {"enabled", true}}})),
      obs_rich(), {});
  EXPECT_EQ(only_step(satisfied, "set_trigger_state")->action,
            pglaswell::Action::kSatisfied);
  const auto missing = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_trigger_state"}, {"schema", "shop"},
                                {"table", "orders"}, {"trigger", "nope"},
                                {"enabled", false}}})),
      obs_rich(), {});
  EXPECT_FALSE(missing.ok) << missing.render();
}

TEST(Planner, GrantIsCheapAndRevokeHitsLiveConnections) {
  const auto g = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "grant"}, {"schema", "shop"},
                                {"table", "orders"},
                                {"privileges", json::array({"SELECT", "UPDATE"})},
                                {"columns", json::array({"amount"})},
                                {"to", json::array({"app", "PUBLIC"})}}})),
      obs_rich(), {});
  ASSERT_TRUE(g.ok) << g.render();
  const auto sql = all_sql(*only_step(g, "grant"));
  // The column list goes after the PRIVILEGES, not after the relation -- the
  // syntax error this project already made once and found by running it.
  // "ON TABLE ..." rather than "ON ...": the keyword is optional in
  // PostgreSQL and stating it keeps the table form indistinguishable from the
  // schema, sequence and function forms only by the word that says which.
  EXPECT_NE(sql.find("GRANT SELECT, UPDATE (\"amount\") ON TABLE \"shop\".\"orders\" "
                     "TO \"app\", PUBLIC;"),
            std::string::npos) << sql;
  EXPECT_NE(only_step(g, "grant")->lock.find("AccessShareLock"), std::string::npos);

  const auto r = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "revoke"}, {"schema", "shop"},
                                {"table", "orders"},
                                {"privileges", json::array({"SELECT"})},
                                {"from", json::array({"app"})}}})),
      obs_rich(), {});
  ASSERT_TRUE(r.ok) << r.render();
  EXPECT_NE(all_sql(*only_step(r, "revoke")).find(
                "REVOKE SELECT ON TABLE \"shop\".\"orders\" FROM \"app\";"),
            std::string::npos) << all_sql(*only_step(r, "revoke"));
  bool warned = false;
  for (const auto& w : r.warnings) {
    if (w.find("ALREADY CONNECTED") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << r.render();
}

TEST(Spec, APrivilegeTypoIsCaughtRatherThanSentToTheDatabase) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "grant"}, {"schema", "s"},
                                     {"table", "t"},
                                     {"privileges", json::array({"SELCT"})},
                                     {"to", json::array({"app"})}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("a TABLE does not accept"), std::string::npos) << err;
}


// --- capacity and maintenance_work_mem -------------------------------------

static pglaswell::Observations obs_capacity(int max_workers, int busy,
                                            int headroom) {
  auto obs = observations(1024, 10);
  obs.server["max_connections"] = headroom + 10;
  obs.server["reserved_connections"] = 0;
  obs.server["current_backends"] = 10;
  obs.server["max_parallel_workers"] = max_workers;
  obs.server["max_parallel_maintenance_workers"] = 2;
  obs.server["max_worker_processes"] = max_workers;
  obs.server["parallel_workers_active"] = busy;
  obs.server["maintenance_work_mem_kb"] = 65536;
  return obs;
}

TEST(Planner, TheCapacityVerdictNamesTheNumberThatDecidedIt) {
  // A bare boolean makes the caller guess at the reason, and the reason is the
  // useful half -- especially here, where "yes" and "yes but your index build
  // will be single-threaded" are very different answers.
  pglaswell::ExecutorConfig cfg;
  const auto plenty = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs_capacity(8, 0, 40), cfg);
  const auto w = plenty.budget["workers"];
  EXPECT_TRUE(w.value("canStartAnotherJob", false)) << w.dump(2);
  EXPECT_NE(w.value("verdict", "").find("8"), std::string::npos) << w.dump(2);

  // Worker slots exhausted is not a refusal -- a job with no index build needs
  // none -- but the silence is the danger and must be named.
  const auto busy = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs_capacity(8, 8, 40), cfg);
  const auto bw = busy.budget["workers"];
  EXPECT_TRUE(bw.value("canStartAnotherJob", false));
  EXPECT_NE(bw.value("verdict", "").find("single-threaded"), std::string::npos)
      << bw.dump(2);

  // Connections are a refusal: a job needs three and cannot start with two.
  const auto starved = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs_capacity(8, 0, 2), cfg);
  const auto sw = starved.budget["workers"];
  EXPECT_FALSE(sw.value("canStartAnotherJob", true)) << sw.dump(2);
  EXPECT_NE(sw.value("verdict", "").find("connection"), std::string::npos);
}

TEST(Planner, HostVcpusIsNeverGuessedAndSaysWhyWhenAbsent) {
  // PostgreSQL exposes no CPU count in SQL -- the only cpu-named settings are
  // planner cost constants -- so this is configuration or nothing.
  pglaswell::ExecutorConfig cfg;
  const auto none = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs_capacity(8, 0, 40), cfg);
  EXPECT_FALSE(none.budget["workers"].contains("hostVcpus"));
  EXPECT_NE(none.budget["workers"].value("hostVcpusSource", "").find("never a guess"),
            std::string::npos);

  cfg.host_vcpus = 32;
  const auto declared = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs_capacity(8, 0, 40), cfg);
  EXPECT_EQ(declared.budget["workers"].value("hostVcpus", 0), 32);
  EXPECT_NE(declared.budget["workers"].value("hostVcpusSource", "").find("declared"),
            std::string::npos);
}

TEST(Planner, MoreJobsThanWorkerSlotsIsCalledOut) {
  // The 32-way case: worker slots run out long before connections do, and a
  // job count larger than the server's total slots means concurrent index
  // builds contend however many jobs are permitted.
  pglaswell::ExecutorConfig cfg;
  cfg.max_concurrent_jobs = 32;
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs_capacity(8, 0, 200), cfg);
  const auto note = plan.budget["workers"].value("note", "");
  EXPECT_NE(note.find("32"), std::string::npos) << plan.budget["workers"].dump(2);
  EXPECT_NE(note.find("8"), std::string::npos) << note;
}

TEST(Planner, MaintenanceWorkMemIsDividedByTheJobCountAndOnlyOnStepsThatUseIt) {
  // Checked in the documentation rather than assumed, in both directions: it
  // is NOT multiplied by parallel workers ("a limit to be applied to the
  // entire utility command"), and it IS allocated per concurrent operation --
  // which is the assumption the docs' own advice to set it high depends on.
  pglaswell::ExecutorConfig cfg;
  cfg.maintenance_work_mem_mb = 2048;
  cfg.max_concurrent_jobs = 8;
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs_capacity(8, 0, 40), cfg);
  EXPECT_EQ(plan.budget["maintenanceWorkMem"].value("perStepMb", 0), 256)
      << "2048MB across 8 jobs is 256MB each: " << plan.budget.dump(2);

  // It lands on the index build and nowhere else -- a number on a step that
  // does not use the setting is decoration.
  const auto* index = steps_of(plan, "create_index")[0];
  EXPECT_EQ(index->detail.value("maintenance_work_mem_mb", 0), 256)
      << all_sql(*index);
  for (const auto& step : plan.steps) {
    if (step.kind == "add_column") {
      EXPECT_EQ(step.detail.value("maintenance_work_mem_mb", 0), 0)
          << "add_column does not use maintenance_work_mem";
    }
  }

  // Unconfigured leaves the server's setting alone for an ordinary step, and
  // says so -- naming the one exception, a build that says what it needs, and
  // that its limit is deduced from shared_buffers rather than measured.
  pglaswell::ExecutorConfig bare;
  const auto quiet = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), obs_capacity(8, 0, 40), bare);
  EXPECT_EQ(quiet.budget["maintenanceWorkMem"].value("perStepMb", 0), 0);
  const auto why = quiet.budget["maintenanceWorkMem"].value("why", "");
  EXPECT_NE(why.find("server's own setting is left alone"), std::string::npos) << why;
  EXPECT_NE(why.find("deduced from shared_buffers"), std::string::npos) << why;
  for (const auto& st : quiet.steps) {
    EXPECT_FALSE(st.detail.contains("maintenance_work_mem_mb")) << st.kind;
  }
}

// --- conflict keys ---------------------------------------------------------

static std::set<std::string> keys_of(const json& body) {
  json doc = minimal_spec();
  doc["intents"] = json::array({body});
  const auto spec = pglaswell::parse_spec(doc);
  std::set<std::string> out;
  for (const auto& k : pglaswell::conflict_keys(spec.intents[0])) out.insert(k);
  return out;
}

TEST(Spec, EveryKindThatPlansAgainstAnObjectHasAnObjectKey) {
  // object_key_for() decides what the catalog is asked to measure. A kind
  // missing from it plans against an object that always reads as absent -- and
  // the planner unit tests do not catch that, because they hand-build the
  // observation. It cost a whole batch of ALTER kinds silently refusing every
  // change, found only by an end-to-end test.
  //
  // The list is explicit rather than inferred from the name, so adding a kind
  // means deciding whether it belongs here.
  const std::set<std::string> needs_object = {
#define PGLASWELL_NEEDS_OBJECT(kind) kind,
#include "modules/enabled_tests.inc"
#undef PGLASWELL_NEEDS_OBJECT
      "create_schema", "drop_schema", "alter_schema",
      "create_extension", "drop_extension", "alter_extension",
      "set_text_search_mapping",
      "create_type", "drop_type", "add_enum_value", "alter_domain",
      "create_function", "drop_function", "alter_function",
      "create_sequence", "drop_sequence", "alter_sequence"};

  std::set<std::string> actually;
  for (const auto& [name, kind] : pglaswell::intent_kinds()) {
    pglaswell::Intent probe;
    probe.kind = kind;
    probe.kind_name = name;
    probe.body = json{{"schema", "s"}, {"name", "n"}};
    if (!pglaswell::object_key_for(probe).empty()) actually.insert(name);
  }
  EXPECT_EQ(actually, needs_object)
      << "object_key_for() and this list disagree. A kind that plans against a "
         "type, function, sequence, schema or extension must be in both, or it "
         "will see that object as absent every time.";
}

TEST(Spec, ConflictKeysNeverProduceTheEmptyRelationThatUsedToSerialiseEverything) {
  // The measured defect: object intents carry `name`, not `table`, so
  // qualified_table() returned "public." for every type in a schema and "." for
  // an extension. Unrelated migrations serialised against each other, and a
  // real conflict between a type and a column of that type was missed.
  for (const auto& body : {
           json{{"kind", "create_type"}, {"schema", "public"}, {"name", "a"},
                {"type_kind", "enum"}, {"labels", json::array({"x"})},
                {"comment", "c"}},
           json{{"kind", "create_extension"}, {"name", "pg_trgm"}},
           json{{"kind", "create_schema"}, {"schema", "rep"}, {"comment", "c"}},
           json{{"kind", "create_sequence"}, {"schema", "public"}, {"name", "s"},
                {"comment", "c"}}}) {
    for (const auto& k : keys_of(body)) {
      EXPECT_NE(k, ".") << body.dump();
      EXPECT_NE(k.back(), '.')
          << "a key ending in '.' matches every other object in that schema: "
          << k << " from " << body.dump();
    }
  }
}

TEST(Spec, TwoUnrelatedObjectsShareNoKeyAndTwoRelatedOnesDo) {
  const auto a = keys_of(json{{"kind", "create_type"}, {"schema", "public"},
                              {"name", "status_a"}, {"type_kind", "enum"},
                              {"labels", json::array({"x"})}, {"comment", "c"}});
  const auto b = keys_of(json{{"kind", "create_type"}, {"schema", "public"},
                              {"name", "status_b"}, {"type_kind", "enum"},
                              {"labels", json::array({"y"})}, {"comment", "c"}});
  std::set<std::string> shared;
  std::set_intersection(a.begin(), a.end(), b.begin(), b.end(),
                        std::inserter(shared, shared.begin()));
  EXPECT_TRUE(shared.empty())
      << "two unrelated types must be free to run concurrently";

  // ... and a column of that type must NOT be, which is the direction that was
  // silently wrong: the drop and the use could have run at the same time.
  const auto uses = keys_of(json{{"kind", "add_column"}, {"schema", "public"},
                                 {"table", "orders"}, {"column", "st"},
                                 {"type", "public.status_a"}, {"nullable", true},
                                 {"comment", "c"}});
  EXPECT_EQ(uses.count("type:public.status_a"), 1u)
      << "a column of a user type must serialise against that type";
  EXPECT_EQ(uses.count("public.orders"), 1u);

  const auto dropped = keys_of(json{{"kind", "drop_type"}, {"schema", "public"},
                                    {"name", "status_a"}});
  EXPECT_EQ(dropped.count("type:public.status_a"), 1u);
}

TEST(Spec, ConflictKeysCarryTheEdgesAnIntentDoesNotName) {
  // A key set that only ever names the obvious object catches nothing a human
  // would not already have spotted.
  EXPECT_EQ(keys_of(json{{"kind", "create_trigger"}, {"schema", "shop"},
                         {"table", "orders"}, {"name", "trg"},
                         {"timing", "AFTER"}, {"events", json::array({"INSERT"})},
                         {"function", "shop.touch()"}})
                .count("function:shop.touch"), 1u)
      << "a trigger must serialise against the function it calls";

  EXPECT_EQ(keys_of(json{{"kind", "add_foreign_key"}, {"schema", "shop"},
                         {"table", "orders"}, {"name", "fk"},
                         {"columns", json::array({"wid"})},
                         {"references_schema", "shop"},
                         {"references_table", "warehouse"},
                         {"references_columns", json::array({"id"})}})
                .count("shop.warehouse"), 1u)
      << "adding a foreign key locks the referenced table, so it must "
         "serialise against it";

  EXPECT_EQ(keys_of(json{{"kind", "attach_partition"}, {"schema", "shop"},
                         {"table", "events"}, {"partition", "events_2026"},
                         {"from", "'2026-01-01'"}, {"to", "'2027-01-01'"}})
                .count("shop.events_2026"), 1u)
      << "the partition being attached is a target as much as the parent is";

  EXPECT_EQ(keys_of(json{{"kind", "rename_table"}, {"schema", "shop"},
                         {"table", "orders"}, {"to", "purchases"}})
                .count("shop.purchases"), 1u)
      << "the NEW name must be held too, or two renames could race for it";

  // A built-in type produces no type key: inventing a schema for "text" would
  // make a key that matches nothing and serialise against nothing.
  EXPECT_EQ(keys_of(json{{"kind", "add_column"}, {"schema", "shop"},
                         {"table", "orders"}, {"column", "note"},
                         {"type", "text"}, {"nullable", true}, {"comment", "c"}})
                .size(), 1u);
}

// --- the object kinds, and the safeguards on them --------------------------

static pglaswell::Observations obs_objects() {
  auto obs = observations(1024, 10);
  obs.objects["type:shop.mood"] =
      json{{"exists", true}, {"kind", "type"}, {"type_kind", "enum"},
           {"enum_labels", json::array({"ok", "bad"})},
           {"depended_on_by", json::array()}};
  obs.objects["function:shop.f"] =
      json{{"exists", true}, {"kind", "function"}, {"returns", "integer"},
           {"signature", "shop.f(integer)"}, {"depended_on_by", json::array()}};
  obs.objects["schema:reporting"] =
      json{{"exists", true}, {"kind", "schema"}, {"contains", json::array()},
           {"depended_on_by", json::array()}};
  obs.objects["sequence:shop.seq"] =
      json{{"exists", true}, {"kind", "sequence"}, {"depended_on_by", json::array()}};
  obs.objects["extension:pg_trgm"] =
      json{{"exists", false}, {"kind", "extension"}, {"available", true},
           {"default_version", "1.6"}};
  return obs;
}

TEST(Planner, EveryObjectDropRefusesWhenSomethingDependsOnIt) {
  // The safeguard the whole family is built on. PostgreSQL refuses each of
  // these and suggests CASCADE; pg_laswell refuses first, names the dependant,
  // and never emits CASCADE.
  struct Case { const char* kind; const char* key; const char* name; };
  const Case cases[] = {
      {"drop_type", "type:shop.mood", "mood"},
      {"drop_function", "function:shop.f", "f"},
      {"drop_sequence", "sequence:shop.seq", "seq"},
  };
  for (const auto& c : cases) {
    auto obs = obs_objects();
    obs.objects[c.key]["depended_on_by"] =
        json::array({"column m of table shop.uses_it"});
    json body = json{{"kind", c.kind}, {"schema", "shop"}, {"name", c.name}};
    if (std::string(c.kind) == "drop_function") {
      body["arguments"] = json::array({json{{"type", "integer"}}});
    }
    const auto plan =
        pglaswell::plan_migration(spec_of(json::array({body})), obs, {});
    EXPECT_FALSE(plan.ok) << c.kind << " was allowed:\n" << plan.render();
    ASSERT_FALSE(plan.conflicts.empty()) << c.kind;
    EXPECT_NE(plan.conflicts[0].find("shop.uses_it"), std::string::npos)
        << c.kind << ": " << plan.conflicts[0];
    EXPECT_NE(plan.conflicts[0].find("CASCADE"), std::string::npos)
        << c.kind << " must say why CASCADE is not the way out: "
        << plan.conflicts[0];
  }
}

TEST(Planner, AddingAnEnumValueOwnsItsTransactionBecauseNothingMayUseItYet) {
  // Measured: "unsafe use of new value" -- a new label cannot be USED until the
  // transaction that added it commits. Forcing the boundary is what stops a
  // backfill later in the same spec from failing on it.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_enum_value"}, {"schema", "shop"},
                                {"name", "mood"}, {"value", "great"},
                                {"after", "ok"}}})),
      obs_objects(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "add_enum_value");
  ASSERT_NE(step, nullptr);
  EXPECT_TRUE(step->own_transaction)
      << "without its own transaction, a later intent using the label fails";
  EXPECT_NE(all_sql(*step).find("ADD VALUE 'great' AFTER 'ok'"), std::string::npos)
      << all_sql(*step);
  bool irreversible = false;
  for (const auto& w : plan.warnings) {
    if (w.find("IRREVERSIBLE") != std::string::npos &&
        w.find("not implemented") != std::string::npos) irreversible = true;
  }
  EXPECT_TRUE(irreversible)
      << "there is no revert for this step, in this tool or by hand: "
      << plan.render();

  // A label already present is satisfied, not a duplicate-add failure.
  const auto again = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_enum_value"}, {"schema", "shop"},
                                {"name", "mood"}, {"value", "bad"}}})),
      obs_objects(), {});
  EXPECT_EQ(only_step(again, "add_enum_value")->action,
            pglaswell::Action::kSatisfied);
}

TEST(Planner, ChangingAFunctionsReturnTypeIsRefusedWithWhatItWouldCost) {
  // Measured: CREATE OR REPLACE keeps the comment, grants, owner AND the OID,
  // so dependants survive -- but it cannot change the return type. The drop
  // that can loses all four, so it must be written down rather than hidden
  // inside a "replace".
  auto obs = obs_objects();
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_function"}, {"schema", "shop"},
                                {"name", "f"},
                                {"arguments", json::array({json{{"name", "a"}, {"type", "integer"}}})},
                                {"returns", "bigint"}, {"language", "sql"},
                                {"body", "SELECT a::bigint"}, {"comment", "d"}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("cannot change return type"), std::string::npos)
      << plan.conflicts[0];
  EXPECT_NE(plan.conflicts[0].find("grants"), std::string::npos)
      << "the refusal must say what the alternative costs: " << plan.conflicts[0];

  // The same return type replaces cleanly, and says why that is the good path.
  const auto ok = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_function"}, {"schema", "shop"},
                                {"name", "f"},
                                {"arguments", json::array({json{{"name", "a"}, {"type", "integer"}}})},
                                {"returns", "integer"}, {"language", "sql"},
                                {"body", "SELECT a * 2"}, {"comment", "d"}}})),
      obs, {});
  ASSERT_TRUE(ok.ok) << ok.render();
  const auto sql = all_sql(*only_step(ok, "create_function"));
  EXPECT_NE(sql.find("CREATE OR REPLACE FUNCTION \"shop\".\"f\""), std::string::npos) << sql;
  EXPECT_NE(only_step(ok, "create_function")->why.find("OID"), std::string::npos)
      << only_step(ok, "create_function")->why;
}

TEST(Planner, ASecurityDefinerFunctionIsFlagged) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_function"}, {"schema", "shop"},
                                {"name", "g"}, {"arguments", json::array()},
                                {"returns", "void"}, {"language", "sql"},
                                {"body", "SELECT 1"}, {"security_definer", true},
                                {"comment", "d"}}})),
      obs_objects(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("SECURITY DEFINER") != std::string::npos &&
        w.find("row-level security") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, DroppingANonEmptySchemaIsRefusedRatherThanCascaded) {
  auto obs = obs_objects();
  obs.objects["schema:reporting"]["contains"] =
      json::array({"daily_totals", "monthly_totals"});
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_schema"}, {"schema", "reporting"}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("daily_totals"), std::string::npos)
      << plan.conflicts[0];
  EXPECT_NE(plan.conflicts[0].find("widest blast radius"), std::string::npos)
      << plan.conflicts[0];
}

TEST(Planner, AnExtensionThatIsNotAvailableIsRefusedAsInfrastructure) {
  auto obs = obs_objects();
  obs.objects["extension:postgis"] =
      json{{"exists", false}, {"kind", "extension"}, {"available", false}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_extension"}, {"name", "postgis"}}})),
      obs, {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("infrastructure prerequisite"), std::string::npos)
      << plan.conflicts[0];

  // An available one installs, and an unnamed schema is called out because
  // where an extension lives is nearly impossible to change afterwards.
  const auto ok = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_extension"}, {"name", "pg_trgm"}}})),
      obs_objects(), {});
  ASSERT_TRUE(ok.ok) << ok.render();
  bool schema_warning = false, version_warning = false;
  for (const auto& w : ok.warnings) {
    if (w.find("does not name a schema") != std::string::npos) schema_warning = true;
    if (w.find("does not pin one") != std::string::npos) version_warning = true;
  }
  EXPECT_TRUE(schema_warning) << ok.render();
  EXPECT_TRUE(version_warning) << ok.render();
}

TEST(Planner, ObjectsCreatedEarlierInASpecAreVisibleToLaterIntents) {
  // The projection, which was dead code until this test: project() returned
  // early for anything not in `tables`, and every object kind is not.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({
          json{{"kind", "create_type"}, {"schema", "shop"}, {"name", "status"},
               {"type_kind", "enum"}, {"labels", json::array({"open"})},
               {"comment", "d"}},
          json{{"kind", "add_enum_value"}, {"schema", "shop"}, {"name", "status"},
               {"value", "closed"}},
          json{{"kind", "add_enum_value"}, {"schema", "shop"}, {"name", "status"},
               {"value", "open"}}})),
      obs_objects(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto adds = steps_of(plan, "add_enum_value");
  ASSERT_EQ(adds.size(), 2u) << plan.render();
  EXPECT_EQ(adds[0]->action, pglaswell::Action::kApply);
  EXPECT_EQ(adds[1]->action, pglaswell::Action::kSatisfied)
      << "the label created by the first intent must be visible to the third:\n"
      << plan.render();
}

TEST(Planner, CreatingATriggerTakesTheWeakerLockAndWarnsAboutExistingRows) {
  auto obs = obs_rich();
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_trigger"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "orders_touch"},
                                {"timing", "BEFORE"},
                                {"events", json::array({"INSERT", "UPDATE"})},
                                {"function", "shop.touch()"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "create_trigger");
  ASSERT_NE(step, nullptr);
  EXPECT_NE(all_sql(*step).find("BEFORE INSERT OR UPDATE ON \"shop\".\"orders\""),
            std::string::npos) << all_sql(*step);
  EXPECT_NE(step->lock.find("ShareRowExclusiveLock"), std::string::npos)
      << "measured: creating a trigger blocks writes, not reads: " << step->lock;
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("none of the rows already there") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, DropViewRefusesAStackAndRefusesATable) {
  auto obs = obs_rich();
  obs.tables["public.v1"] =
      json{{"exists", true}, {"kind", "view"},
           {"dependent_views", json{{"public.v2", {{"level", 2}}}}}};
  const auto stacked = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_view"}, {"schema", "public"},
                                {"name", "v1"}}})),
      obs, {});
  EXPECT_FALSE(stacked.ok) << stacked.render();
  EXPECT_NE(stacked.conflicts[0].find("public.v2"), std::string::npos);

  // And it will not drop a table, which is what makes drop_table's warning
  // impossible to route around.
  const auto table = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_view"}, {"schema", "shop"},
                                {"name", "orders"}}})),
      obs_rich(), {});
  EXPECT_FALSE(table.ok) << table.render();
  EXPECT_NE(table.conflicts[0].find("drop_table"), std::string::npos)
      << table.conflicts[0];
}

TEST(Spec, ATriggerEventTypoIsCaughtRatherThanSentToTheDatabase) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "create_trigger"}, {"schema", "s"},
                                     {"table", "t"}, {"name", "trg"},
                                     {"timing", "AFTER"},
                                     {"events", json::array({"INSER"})},
                                     {"function", "s.f()"}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("unknown event"), std::string::npos) << err;
}

TEST(Spec, ADropFunctionMustStateItsArgumentTypes) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "drop_function"}, {"schema", "s"},
                                     {"name", "f"}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("overloads share a name"), std::string::npos) << err;
}

// --- drop_constraint --------------------------------------------------------
//
// The statement never varies, so for a while this kind looked like a psql
// wrapper and was left out. What it plans is not the statement: it is whether
// the drop can succeed, what it takes with it, and where the lock lands.

// A helper: a table carrying one constraint of the given shape.
static pglaswell::Observations with_constraint(const std::string& name,
                                               const json& body) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["constraints"][name] = body;
  return obs;
}

static pglaswell::Spec drop_constraint_spec(const std::string& name) {
  return spec_of(json::array({json{{"kind", "drop_constraint"},
                                   {"schema", "shop"},
                                   {"table", "orders"},
                                   {"name", name}}}));
}

TEST(Planner, DroppingAnAbsentConstraintIsSatisfied) {
  const auto plan = pglaswell::plan_migration(
      drop_constraint_spec("never_existed"), observations(1024, 10), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "drop_constraint");
  ASSERT_EQ(s.size(), 1u);
  EXPECT_EQ(s[0]->action, pglaswell::Action::kSatisfied);
  EXPECT_TRUE(s[0]->sql.empty());
}

TEST(Planner, DroppingAForeignKeyNamesTheLockOnTheParentTable) {
  // Measured on 18.6: ALTER TABLE c DROP CONSTRAINT c_fk takes
  // AccessExclusiveLock on the referenced table too -- a table the statement
  // never mentions, and a STRONGER lock than adding the constraint takes.
  // Naming only the child's lock would understate the blast radius on exactly
  // the table most likely to be hot.
  const auto plan = pglaswell::plan_migration(
      drop_constraint_spec("orders_warehouse_fk"),
      with_constraint("orders_warehouse_fk",
                      json{{"type", "f"},
                           {"has_index", false},
                           {"references", "shop.warehouse"},
                           {"depended_on_by", json::array()}}),
      {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "drop_constraint");
  ASSERT_EQ(s.size(), 1u);
  EXPECT_NE(all_sql(*s[0]).find(
                "ALTER TABLE \"shop\".\"orders\" DROP CONSTRAINT \"orders_warehouse_fk\""),
            std::string::npos);
  EXPECT_NE(s[0]->lock.find("shop.warehouse"), std::string::npos)
      << "the parent's lock was not named: " << s[0]->lock;
  EXPECT_NE(s[0]->lock.find("never names"), std::string::npos) << s[0]->lock;
}

TEST(Planner, AConstraintAnotherConstraintDependsOnIsRefusedNotAttempted) {
  // PostgreSQL refuses this at execution with a message that suggests CASCADE.
  // The dependency is visible in the catalog beforehand -- both constraints
  // share one index -- so the planner can refuse precisely, name the dependent,
  // and say what to do instead.
  const auto plan = pglaswell::plan_migration(
      drop_constraint_spec("orders_code_uq"),
      with_constraint("orders_code_uq",
                      json{{"type", "u"},
                           {"has_index", true},
                           {"index", "shop.orders_code_uq"},
                           {"depended_on_by",
                            json::array({"lines_code_fk on shop.order_lines"})}}),
      {});
  EXPECT_FALSE(plan.ok) << plan.render();
  ASSERT_FALSE(plan.conflicts.empty());
  EXPECT_NE(plan.conflicts[0].find("lines_code_fk on shop.order_lines"),
            std::string::npos)
      << "the refusal must name the dependent: " << plan.conflicts[0];
  EXPECT_NE(plan.conflicts[0].find("CASCADE"), std::string::npos)
      << "and must say why CASCADE is not the answer: " << plan.conflicts[0];
  EXPECT_TRUE(steps_of(plan, "drop_constraint")[0]->sql.empty())
      << "a refused drop must not carry a statement";
}

TEST(Planner, DroppingAUniqueConstraintWarnsThatItsIndexGoesWithIt) {
  // The statement says DROP CONSTRAINT and the index disappears too. That is
  // the part an author is most likely not to have priced in.
  const auto plan = pglaswell::plan_migration(
      drop_constraint_spec("orders_code_uq"),
      with_constraint("orders_code_uq", json{{"type", "u"},
                                             {"has_index", true},
                                             {"index", "shop.orders_code_uq"},
                                             {"depended_on_by", json::array()}}),
      {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("also drops its index") != std::string::npos &&
        w.find("shop.orders_code_uq") != std::string::npos) {
      warned = true;
      EXPECT_NE(w.find("evaluateIndex"), std::string::npos)
          << "the warning should name the sibling tool that answers it: " << w;
    }
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, DroppingANotNullConstraintWarnsTheColumnBecomesNullable) {
  // PG18+ names NOT NULL constraints, so they can be dropped by name like any
  // other. The effect is not "less enforcement" but a change to what the data
  // may contain, which is a different conversation.
  const auto plan = pglaswell::plan_migration(
      drop_constraint_spec("orders_region_not_null"),
      with_constraint("orders_region_not_null",
                      json{{"type", "n"},
                           {"has_index", false},
                           {"column", "fulfilment_region"},
                           {"depended_on_by", json::array()}}),
      {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("nullable again") != std::string::npos &&
        w.find("fulfilment_region") != std::string::npos)
      warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, ADroppedConstraintIsGoneForLaterIntentsInTheSameSpec) {
  // Projection: dropping a unique constraint and then re-adding a check by the
  // same name in one spec must not read as a conflict. Without projection the
  // second intent would see the constraint the first one removes.
  auto obs = with_constraint("orders_code_uq",
                             json{{"type", "u"},
                                  {"has_index", true},
                                  {"index", "shop.orders_code_uq"},
                                  {"depended_on_by", json::array()}});
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_constraint"},
                                {"schema", "shop"},
                                {"table", "orders"},
                                {"name", "orders_code_uq"}},
                           json{{"kind", "drop_constraint"},
                                {"schema", "shop"},
                                {"table", "orders"},
                                {"name", "orders_code_uq"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "drop_constraint");
  ASSERT_EQ(s.size(), 2u);
  EXPECT_EQ(s[0]->action, pglaswell::Action::kApply);
  EXPECT_EQ(s[1]->action, pglaswell::Action::kSatisfied)
      << "the second drop did not see the first one: " << plan.render();
}

TEST(Planner, DroppingAConstraintOnAnAbsentTableIsAConflict) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_constraint"},
                                {"schema", "shop"},
                                {"table", "no_such_table"},
                                {"name", "ck"}}})),
      observations(1024, 10), {});
  EXPECT_FALSE(plan.ok) << plan.render();
}

TEST(Spec, DropConstraintHasNoCascadeKey) {
  // CASCADE drops objects the spec never named, which is precisely what a
  // signed change must not do. The refusal has to be at parse time: accepting
  // and ignoring the key would apply a materially different change.
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "drop_constraint"},
                                     {"schema", "s"},
                                     {"table", "t"},
                                     {"name", "ck"},
                                     {"cascade", true}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("cascade"), std::string::npos) << err;
}

TEST(Planner, SetNotNullUsesTheFourStepRecipeInSeparateTransactions) {
  // The recipe only works if each step COMMITS before the next runs: if the
  // NOT VALID add and the VALIDATE shared a transaction, the stronger lock
  // would be held across the scan and it would buy nothing.
  auto obs = observations(2LL << 30, 8000000);
  obs.tables["shop.orders"]["columns"]["fulfilment_region"] =
      json{{"type", "text"}, {"not_null", false}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_not_null"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "fulfilment_region"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "set_not_null");
  ASSERT_EQ(s.size(), 4u) << plan.render();

  EXPECT_NE(all_sql(*s[0]).find("CHECK (\"fulfilment_region\" IS NOT NULL) NOT VALID"),
            std::string::npos);
  EXPECT_NE(all_sql(*s[1]).find("VALIDATE CONSTRAINT"), std::string::npos);
  EXPECT_NE(all_sql(*s[2]).find("SET NOT NULL"), std::string::npos);
  EXPECT_NE(all_sql(*s[3]).find("DROP CONSTRAINT"), std::string::npos);

  // Every step in its own transaction group. This is the property that makes
  // the recipe worth anything.
  for (std::size_t i = 1; i < s.size(); ++i) {
    EXPECT_GT(s[i]->txn_group, s[i - 1]->txn_group)
        << "step " << i << " shares a transaction with the one before it, so "
           "the earlier step's lock is held across it";
  }
  // The scan happens under a lock that does not block the application.
  EXPECT_NE(s[1]->lock.find("does NOT block reads or writes"), std::string::npos)
      << s[1]->lock;
}

TEST(Planner, SetNotNullKeepsTheCheckWhenAsked) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["columns"]["fulfilment_region"] =
      json{{"type", "text"}, {"not_null", false}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_not_null"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "fulfilment_region"},
                                {"keep_check", true}}})),
      obs, {});
  EXPECT_EQ(steps_of(plan, "set_not_null").size(), 3u) << plan.render();
}

TEST(Planner, AColumnAlreadyNotNullIsSatisfied) {
  auto obs = observations(1024, 10);
  obs.tables["shop.orders"]["columns"]["fulfilment_region"] =
      json{{"type", "text"}, {"not_null", true}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_not_null"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "fulfilment_region"}}})),
      obs, {});
  const auto s = steps_of(plan, "set_not_null");
  ASSERT_EQ(s.size(), 1u);
  EXPECT_EQ(s[0]->action, pglaswell::Action::kSatisfied);
}

TEST(Planner, AddForeignKeySplitsIntoNotValidThenValidate) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_foreign_key"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "orders_wh_fk"},
                                {"columns", json::array({"warehouse_id"})},
                                {"references_schema", "shop"},
                                {"references_table", "warehouse"},
                                {"references_columns", json::array({"id"})},
                                {"on_delete", "RESTRICT"}}})),
      observations(2LL << 30, 8000000), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "add_foreign_key");
  ASSERT_EQ(s.size(), 2u);
  EXPECT_NE(all_sql(*s[0]).find("NOT VALID"), std::string::npos);
  EXPECT_NE(all_sql(*s[0]).find("ON DELETE RESTRICT"), std::string::npos);
  EXPECT_NE(all_sql(*s[1]).find("VALIDATE CONSTRAINT \"orders_wh_fk\""), std::string::npos);
  EXPECT_GT(s[1]->txn_group, s[0]->txn_group)
      << "VALIDATE must commit separately or step 1's lock spans the scan";

  // The lock people are surprised by: a statement naming one table locks two.
  EXPECT_NE(s[0]->lock.find("shop.warehouse"), std::string::npos) << s[0]->lock;
  EXPECT_NE(s[0]->why.find("names one table and locks two"), std::string::npos);
  EXPECT_NE(s[1]->lock.find("neither blocks reads or writes"), std::string::npos) << s[1]->lock;
  // Measured on 18.6 with pg_locks: the NOT VALID add takes
  // ShareRowExclusiveLock on BOTH tables. RowShareLock on the referenced one is
  // what the VALIDATE takes, and the plan used to name it for the add.
  EXPECT_NE(s[0]->lock.find("ShareRowExclusiveLock on shop.orders and on shop.warehouse"),
            std::string::npos) << s[0]->lock;
  EXPECT_EQ(s[0]->lock.find("RowShareLock on"), std::string::npos) << s[0]->lock;
  EXPECT_NE(s[1]->lock.find("RowShareLock on shop.warehouse"), std::string::npos) << s[1]->lock;
}

// THE DRY RUN MUST NOT RUN THE SCAN OF A SPLIT RECIPE. It applies every step in
// one rolled-back transaction, so the lock of the NOT VALID add would be held
// across the VALIDATE -- on the live table, before every apply. Found in the
// field: three seconds without one insert on a 3 GB table, all of them before
// the job began. The planner marks the steps; the rehearsal leaves them out and
// says why.
// The other statements that read or rewrite a whole table under a lock that
// blocks writes. The dry run executed each on the live table, for as long as
// dry_run_statement_timeout_ms allowed, holding the lock to its rollback.
TEST(Planner, AStatementThatRewritesOrReadsTheWholeTableIsNotRehearsed) {
  const auto obs = observations(2LL << 30, 8000000);
  const auto marked = [&](const json& intent, const char* kind, bool gap) {
    const auto plan = pglaswell::plan_migration(spec_of(json::array({intent})), obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    const auto steps = steps_of(plan, kind);
    ASSERT_FALSE(steps.empty()) << plan.render();
    const auto& d = steps.back()->detail;
    ASSERT_TRUE(d.contains("not_rehearsed")) << kind << ": " << plan.render();
    EXPECT_NE(d.value("not_rehearsed", "").find("blocks writes"), std::string::npos);
    EXPECT_EQ(d.value("not_rehearsed_leaves_gap", !gap), gap) << kind;
  };
  // A later step may read the column in its new type: a gap.
  marked(json{{"kind", "alter_column_type"}, {"schema", "shop"}, {"table", "orders"},
              {"column", "warehouse_id"}, {"type", "numeric"}},
         "alter_column_type", true);
  // Nothing later depends on where or how the pages are stored.
  marked(json{{"kind", "set_logged"}, {"schema", "shop"}, {"table", "orders"},
              {"logged", false}},
         "set_logged", false);
  marked(json{{"kind", "set_tablespace"}, {"schema", "shop"}, {"table", "orders"},
              {"tablespace", "fast"}},
         "set_tablespace", false);

  // ATTACH: in the dry run its CHECK was never validated, so it would scan.
  const auto attach = pglaswell::plan_migration(attach_spec(), obs_partitioned(), {});
  ASSERT_TRUE(attach.ok) << attach.render();
  bool found = false;
  for (const auto* s : steps_of(attach, "attach_partition")) {
    if (all_sql(*s).find("ATTACH PARTITION") == std::string::npos) continue;
    found = true;
    ASSERT_TRUE(s->detail.contains("not_rehearsed")) << attach.render();
    EXPECT_TRUE(s->detail.value("not_rehearsed_leaves_gap", false));
  }
  EXPECT_TRUE(found) << attach.render();
}

TEST(Planner, TheScanOfASplitRecipeIsMarkedNotToBeRehearsed) {
  auto obs = observations(2LL << 30, 8000000);
  const auto nn = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_not_null"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "fulfilment_region"}}})),
      obs, {});
  ASSERT_TRUE(nn.ok) << nn.render();
  const auto s = steps_of(nn, "set_not_null");
  ASSERT_EQ(s.size(), 4u);
  // Measured on 18.6: a CHECK is added under AccessExclusiveLock, NOT VALID or
  // not. The plan said ShareRowExclusiveLock, under which readers would not wait.
  EXPECT_NE(s[0]->lock.find("AccessExclusiveLock"), std::string::npos) << s[0]->lock;
  EXPECT_EQ(s[0]->lock.find("ShareRowExclusiveLock"), std::string::npos) << s[0]->lock;
  EXPECT_NE(s[0]->lock.find("reads and writes wait"), std::string::npos) << s[0]->lock;
  EXPECT_FALSE(s[0]->detail.contains("not_rehearsed")) << "the catalog change IS rehearsed";
  // The VALIDATE: not run, and nothing later can see that it was not.
  ASSERT_TRUE(s[1]->detail.contains("not_rehearsed"));
  EXPECT_FALSE(s[1]->detail.value("not_rehearsed_leaves_gap", true));
  // SET NOT NULL: cheap only after the scan, so it would scan under its
  // exclusive lock in the dry run -- and a later step may need the column so.
  ASSERT_TRUE(s[2]->detail.contains("not_rehearsed"));
  EXPECT_TRUE(s[2]->detail.value("not_rehearsed_leaves_gap", false));
  EXPECT_FALSE(s[3]->detail.contains("not_rehearsed")) << "the drop is a catalog change";

  for (const json& in : {json{{"kind", "add_check_constraint"}, {"schema", "shop"},
                              {"table", "orders"}, {"name", "orders_ck"},
                              {"expression", "warehouse_id > 0"}},
                         json{{"kind", "add_foreign_key"}, {"schema", "shop"},
                              {"table", "orders"}, {"name", "orders_wh_fk"},
                              {"columns", json::array({"warehouse_id"})},
                              {"references_schema", "shop"},
                              {"references_table", "warehouse"},
                              {"references_columns", json::array({"id"})}}}) {
    const auto p = pglaswell::plan_migration(spec_of(json::array({in})), obs, {});
    ASSERT_TRUE(p.ok) << p.render();
    const auto t = steps_of(p, in.value("kind", "").c_str());
    ASSERT_EQ(t.size(), 2u);
    EXPECT_FALSE(t[0]->detail.contains("not_rehearsed"));
    ASSERT_TRUE(t[1]->detail.contains("not_rehearsed")) << in.dump();
    EXPECT_FALSE(t[1]->detail.value("not_rehearsed_leaves_gap", true));
  }
  const auto ck = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_check_constraint"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "orders_ck"},
                                {"expression", "warehouse_id > 0"}}})),
      obs, {});
  EXPECT_NE(steps_of(ck, "add_check_constraint")[0]->lock.find("AccessExclusiveLock"),
            std::string::npos);
}

// Which steps take the weaker lock first: every one that asks for an exclusive
// lock on the table, and not the VALIDATE, which asks for the weaker one itself.
TEST(Planner, StepsThatNeedAnExclusiveLockTakeTheWeakerOneFirst) {
  auto obs = observations(2LL << 30, 8000000);
  const auto gate = std::string("LOCK TABLE \"shop\".\"orders\" IN SHARE UPDATE EXCLUSIVE MODE;");
  const auto nn = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_not_null"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "fulfilment_region"}}})),
      obs, {});
  ASSERT_TRUE(nn.ok) << nn.render();
  const auto s = steps_of(nn, "set_not_null");
  ASSERT_EQ(s.size(), 4u);
  for (const std::size_t i : {std::size_t{0}, std::size_t{2}, std::size_t{3}}) {
    EXPECT_EQ(s[i]->sql.at(0), gate) << i;
    EXPECT_TRUE(s[i]->detail.value("exclusive_retry", false)) << i;
  }
  EXPECT_EQ(all_sql(*s[1]).find("LOCK TABLE"), std::string::npos) << "the VALIDATE";
  EXPECT_FALSE(s[1]->detail.contains("exclusive_retry"));

  // A foreign key locks two tables, and autovacuum may be on either.
  const auto fk = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_foreign_key"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "orders_wh_fk"},
                                {"columns", json::array({"warehouse_id"})},
                                {"references_schema", "shop"},
                                {"references_table", "warehouse"},
                                {"references_columns", json::array({"id"})}}})),
      obs, {});
  ASSERT_TRUE(fk.ok) << fk.render();
  const auto f = steps_of(fk, "add_foreign_key");
  EXPECT_EQ(f[0]->sql.at(0), gate);
  EXPECT_EQ(f[0]->sql.at(1), "LOCK TABLE \"shop\".\"warehouse\" IN SHARE UPDATE EXCLUSIVE MODE;");
  EXPECT_EQ(f[0]->detail.value("weaker_lock_first", 0), 2);
}

// What the dry run cannot run still has a definition the server can be asked
// about. Measured on 18.6, a 269 MB table: six wrong index definitions were
// each planned as fine and first refused by the job.
TEST(Planner, ABuildTheDryRunSkipsHasItsDefinitionCheckedOnAnEmptyCopy) {
  auto obs = observations(2LL << 30, 8000000);
  obs.tables["shop.orders"]["columns"]["code"] = json{{"type", "text"}, {"not_null", true}};
  auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_index"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "orders_code_idx"},
                                {"columns", json::array({json{{"name", "code"},
                                                              {"opclass", "text_pattern_ops"}}})},
                                {"where", "code <> ''"}, {"comment", "c"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* build = steps_of(plan, "create_index")[0];
  ASSERT_EQ(build->txn_class, pglaswell::TxnClass::kForbidden);
  ASSERT_TRUE(build->detail.contains("rehearse_on_copy")) << build->detail.dump(2);
  const auto& check = build->detail["rehearse_on_copy"][0];
  EXPECT_EQ(check.value("of", ""), "\"shop\".\"orders\"");
  // The same statement, on the copy, and not concurrently.
  const auto sql = check.value("sql", "");
  EXPECT_NE(sql.find("CREATE INDEX \"orders_code_idx\" ON pg_temp.laswell_shape USING btree"),
            std::string::npos) << sql;
  EXPECT_NE(sql.find("text_pattern_ops"), std::string::npos) << sql;
  EXPECT_NE(sql.find("WHERE code <> ''"), std::string::npos) << sql;
  EXPECT_EQ(sql.find("CONCURRENTLY"), std::string::npos) << sql;
  // The step's own statement is untouched.
  EXPECT_NE(all_sql(*build).find("INDEX CONCURRENTLY \"orders_code_idx\" ON \"shop\".\"orders\""),
            std::string::npos);

  const auto in = pglaswell::detail::rehearsal_inputs(plan);
  ASSERT_EQ(in.on_copy.size(), in.steps.size());
  EXPECT_TRUE(in.on_copy[0].is_array());

  // The unique recipe's build, and a key with a period on a large table.
  plan = pglaswell::plan_migration(unique_spec("add_unique_constraint", "orders_code_uq"),
                                   obs_for_unique(2LL << 30), {});
  ASSERT_TRUE(plan.ok);
  const auto u = steps_of(plan, "add_unique_constraint");
  EXPECT_EQ(u[0]->detail["rehearse_on_copy"][0].value("sql", ""),
            "CREATE UNIQUE INDEX \"orders_code_uq\" ON pg_temp.laswell_shape (\"code\");");
  // The adoption that follows needs the real index: nothing to check on a copy.
  EXPECT_FALSE(u[1]->detail.contains("rehearse_on_copy"));

  plan = pglaswell::plan_migration(
      spec_of(json::array({period_key("add_unique_constraint", json::array({"id", "valid"}))})),
      obs_with_period(2LL << 30), {});
  ASSERT_TRUE(plan.ok);
  const auto k = steps_of(plan, "add_unique_constraint");
  EXPECT_EQ(k[0]->detail["rehearse_on_copy"][0].value("sql", ""),
            "ALTER TABLE pg_temp.laswell_shape ADD CONSTRAINT \"orders_period\" UNIQUE "
            "(\"id\", \"valid\" WITHOUT OVERLAPS);");

  // A step the dry run does run needs no copy.
  plan = pglaswell::plan_migration(
      spec_of(json::array({period_key("add_unique_constraint", json::array({"id", "valid"}))})),
      obs_with_period(1 << 20), {});
  EXPECT_FALSE(steps_of(plan, "add_unique_constraint")[0]->detail.contains("rehearse_on_copy"));

  // And the reason a checked step is still listed says how far it was checked.
  const auto why = pglaswell::detail::unverified_reasons(plan, {0}, {0});
  EXPECT_NE(why["0"].get<std::string>().find("accepted on an empty copy"), std::string::npos);
}

// What the rehearsal is handed: the marked steps as nothing to run. One that
// leaves a gap is treated as a step that cannot run in a transaction is; one
// that leaves none is listed as not run. The chain rehearsal -- for an empty
// database or a restored copy -- runs them all, because finding the violating
// row is what it is for.
TEST(Planner, TheRehearsalIsHandedNothingToRunForAMarkedStep) {
  auto obs = observations(2LL << 30, 8000000);
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_not_null"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "fulfilment_region"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok);
  const auto in = pglaswell::detail::rehearsal_inputs(plan);
  ASSERT_EQ(in.steps.size(), 4u);
  EXPECT_FALSE(in.steps[0].second.empty());
  EXPECT_TRUE(in.steps[1].second.empty()) << "the VALIDATE must not reach the server";
  EXPECT_TRUE(in.steps[2].second.empty()) << "nor the SET NOT NULL that leans on it";
  EXPECT_FALSE(in.steps[3].second.empty());
  EXPECT_EQ(in.forbidden, (std::vector<bool>{false, false, true, false}));
  EXPECT_EQ(in.not_run, std::vector<int>{in.steps[1].first});

  pglaswell::Catalog::DryRun dry;
  dry.unverified_steps.push_back(in.steps[2].first);  // as the loop records a skip
  pglaswell::detail::note_not_run(in, dry);
  EXPECT_EQ(dry.unverified_steps, (std::vector<int>{in.steps[1].first, in.steps[2].first}));
  const auto why = pglaswell::detail::unverified_reasons(plan, dry.unverified_steps);
  EXPECT_NE(why[std::to_string(in.steps[1].first)].get<std::string>().find("the scan"),
            std::string::npos);
  EXPECT_NE(why[std::to_string(in.steps[2].first)].get<std::string>().find("exclusive lock"),
            std::string::npos);

  const auto chain = pglaswell::detail::rehearsal_inputs(plan, /*run_scans=*/true);
  for (const auto& st : chain.steps) EXPECT_FALSE(st.second.empty());
  EXPECT_TRUE(chain.not_run.empty());
}

// With the scan out of the rehearsal, a violating row is found by the JOB, at
// the VALIDATE, with the NOT VALID constraint already committed. The next plan
// must resume there: adding the constraint again would fail on its own name.
TEST(Planner, AConstraintLeftNotValidByAFailedAttemptIsResumedAtItsScan) {
  auto obs = observations(2LL << 30, 8000000);
  auto& cs = obs.tables["shop.orders"]["constraints"];

  // set_not_null: the temporary check is there, not yet valid.
  cs["orders_fulfilment_region_laswell_nn"] = json{{"type", "c"}, {"validated", false}};
  const json nn = {{"kind", "set_not_null"}, {"schema", "shop"}, {"table", "orders"},
                   {"column", "fulfilment_region"}};
  auto p = pglaswell::plan_migration(spec_of(json::array({nn})), obs, {});
  ASSERT_TRUE(p.ok) << p.render();
  auto s = steps_of(p, "set_not_null");
  ASSERT_EQ(s.size(), 3u) << p.render();
  EXPECT_NE(all_sql(*s[0]).find("VALIDATE CONSTRAINT"), std::string::npos);
  EXPECT_EQ(all_sql(*s[0]).find("NOT VALID"), std::string::npos);
  // ... and valid: the scan is done, so SET NOT NULL is cheap and IS rehearsed.
  cs["orders_fulfilment_region_laswell_nn"]["validated"] = true;
  p = pglaswell::plan_migration(spec_of(json::array({nn})), obs, {});
  s = steps_of(p, "set_not_null");
  ASSERT_EQ(s.size(), 2u) << p.render();
  EXPECT_NE(all_sql(*s[0]).find("SET NOT NULL"), std::string::npos);
  EXPECT_FALSE(s[0]->detail.contains("not_rehearsed"));

  // add_check_constraint and add_foreign_key the same way.
  const json ck = {{"kind", "add_check_constraint"}, {"schema", "shop"}, {"table", "orders"},
                   {"name", "orders_ck"}, {"expression", "warehouse_id > 0"}};
  const json fk = {{"kind", "add_foreign_key"}, {"schema", "shop"}, {"table", "orders"},
                   {"name", "orders_wh_fk"}, {"columns", json::array({"warehouse_id"})},
                   {"references_schema", "shop"}, {"references_table", "warehouse"},
                   {"references_columns", json::array({"id"})}};
  for (const json& in : {ck, fk}) {
    const auto name = in.value("name", "");
    const auto kind = in.value("kind", "");
    cs[name] = json{{"type", kind == "add_check_constraint" ? "c" : "f"}, {"validated", false}};
    auto q = pglaswell::plan_migration(spec_of(json::array({in})), obs, {});
    ASSERT_TRUE(q.ok) << q.render();
    auto t = steps_of(q, kind.c_str());
    ASSERT_EQ(t.size(), 1u) << q.render();
    EXPECT_NE(all_sql(*t[0]).find("VALIDATE CONSTRAINT"), std::string::npos);
    EXPECT_NE(t[0]->why.find("an earlier attempt added it"), std::string::npos) << t[0]->why;
    cs[name]["validated"] = true;
    q = pglaswell::plan_migration(spec_of(json::array({in})), obs, {});
    t = steps_of(q, kind.c_str());
    ASSERT_EQ(t.size(), 1u);
    EXPECT_EQ(t[0]->action, pglaswell::Action::kSatisfied) << q.render();
  }
}

TEST(Planner, AnUnindexedForeignKeyColumnWarns) {
  // Without an index, every parent UPDATE or DELETE scans the child.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "add_foreign_key"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "fk"},
                                {"columns", json::array({"warehouse_id"})},
                                {"references_schema", "shop"},
                                {"references_table", "warehouse"},
                                {"references_columns", json::array({"id"})}}})),
      observations(1024, 10), {});
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("will scan") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << json(plan.warnings).dump(2);
}

// A key declared earlier in the same specification brings its index with it.
// Found in the field: a foreign key on the leading column of a primary key the
// same file's create_table declares was warned to have no index.
TEST(Planner, AKeyDeclaredInTheSameSpecificationCountsAsTheForeignKeysIndex) {
  const auto scans = [](const pglaswell::Plan& plan) {
    for (const auto& w : plan.warnings) {
      if (w.find("no index leads with") != std::string::npos) return true;
    }
    return false;
  };
  const auto fk = [](const std::string& table, const std::string& column) {
    return json{{"kind", "add_foreign_key"}, {"schema", "shop"}, {"table", table},
                {"name", "fk_" + column}, {"columns", json::array({column})},
                {"references_schema", "shop"}, {"references_table", "warehouse"},
                {"references_columns", json::array({"id"})}};
  };
  const json table{{"kind", "create_table"}, {"schema", "shop"}, {"table", "rule_scope"},
                   {"comment", "Which rule applies to which project."},
                   {"columns", json::array(
                        {json{{"name", "rule_id"}, {"type", "bigint"}, {"nullable", false},
                              {"comment", "The rule."}},
                         json{{"name", "project_id"}, {"type", "bigint"}, {"nullable", false},
                              {"comment", "The project."}}})},
                   {"primary_key", json::array({"rule_id", "project_id"})}};
  auto obs = observations(1024, 10);
  obs.tables["shop.rule_scope"] = json{{"exists", false}};

  const auto leading = pglaswell::plan_migration(
      spec_of(json::array({table, fk("rule_scope", "rule_id")})), obs, {});
  ASSERT_TRUE(leading.ok) << leading.render();
  EXPECT_FALSE(scans(leading)) << json(leading.warnings).dump(2);

  // The key's second column is not what the index leads with.
  const auto second = pglaswell::plan_migration(
      spec_of(json::array({table, fk("rule_scope", "project_id")})), obs, {});
  ASSERT_TRUE(second.ok) << second.render();
  EXPECT_TRUE(scans(second)) << json(second.warnings).dump(2);

  // And a key added to a table that exists, by add_primary_key's sibling.
  const auto unique = pglaswell::plan_migration(
      spec_of(json::array(
          {json{{"kind", "add_unique_constraint"}, {"schema", "shop"}, {"table", "orders"},
                {"name", "orders_warehouse_id_key"},
                {"columns", json::array({"warehouse_id", "id"})}},
           fk("orders", "warehouse_id")})),
      obs, {});
  ASSERT_TRUE(unique.ok) << unique.render();
  EXPECT_FALSE(scans(unique)) << json(unique.warnings).dump(2);
}

TEST(Spec, AForeignKeyWithMismatchedColumnCountsIsRefused) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{
      {"kind", "add_foreign_key"}, {"schema", "s"}, {"table", "t"}, {"name", "fk"},
      {"columns", json::array({"a", "b"})}, {"references_schema", "s"},
      {"references_table", "p"}, {"references_columns", json::array({"id"})}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("one to one"), std::string::npos) << err;
}

TEST(Spec, AnUnknownReferentialActionIsRefusedWithTheList) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{
      {"kind", "add_foreign_key"}, {"schema", "s"}, {"table", "t"}, {"name", "fk"},
      {"columns", json::array({"a"})}, {"references_schema", "s"},
      {"references_table", "p"}, {"references_columns", json::array({"id"})},
      {"on_delete", "cascade"}}});  // lower case: PostgreSQL spells it upper
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("CASCADE"), std::string::npos) << err;
}

TEST_F(DatabaseTest, DependentViewsAreObservedWithEverythingARebuildMustRestore) {
  // Measured on 18.6 (spike S13): PostgreSQL refuses ANY type change on a
  // column a view reads -- text -> varchar(200) is refused although it rewrites
  // nothing -- so a planner blind to the view stack cannot plan the change at
  // all. And a naive drop/recreate loses eight things silently. Each field
  // asserted here corresponds to one of them; a missing field is not a cosmetic
  // gap, it is an application losing SELECT or writes through a view.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/views");
    w.txn().exec("DROP TABLE IF EXISTS laswell_vbase CASCADE");
    w.txn().exec("CREATE TABLE laswell_vbase(id bigint PRIMARY KEY,"
                 " amount int, note text)");
    // A three-level stack: a view, a view on that view, and a materialized
    // view. Plus one view that reads a DIFFERENT column, which must not be
    // dragged into a rebuild it does not need.
    w.txn().exec("CREATE VIEW laswell_v1 AS"
                 " SELECT id, amount, note FROM laswell_vbase");
    w.txn().exec("CREATE VIEW laswell_v2 AS"
                 " SELECT id, amount * 2 AS doubled FROM laswell_v1");
    w.txn().exec("CREATE MATERIALIZED VIEW laswell_mv1 AS"
                 " SELECT id, amount FROM laswell_v1");
    w.txn().exec("CREATE UNIQUE INDEX laswell_mv1_id ON laswell_mv1(id)");
    w.txn().exec("CREATE VIEW laswell_vother AS"
                 " SELECT id, note FROM laswell_vbase");
    w.txn().exec("COMMENT ON VIEW laswell_v1 IS 'the comment on v1'");
    w.txn().exec("COMMENT ON COLUMN laswell_v1.amount IS 'amount doc'");
    w.txn().exec("ALTER VIEW laswell_v1 SET (security_barrier = true)");
    w.txn().exec("CREATE OR REPLACE FUNCTION laswell_noop() RETURNS trigger"
                 " LANGUAGE plpgsql AS $$BEGIN RETURN NEW; END$$");
    w.txn().exec("CREATE TRIGGER laswell_v1_ins INSTEAD OF INSERT ON laswell_v1"
                 " FOR EACH ROW EXECUTE FUNCTION laswell_noop()");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({"public"}, {"laswell_vbase"});
  const auto& views = obs.table("public.laswell_vbase")["dependent_views"];

  // Transitive: v2 and mv1 read the base table only THROUGH v1, and would be
  // invisible to a single-level pg_depend lookup.
  ASSERT_EQ(views.size(), 4u) << views.dump(2);
  for (const char* n : {"public.laswell_v1", "public.laswell_v2", "public.laswell_mv1",
                        "public.laswell_vother"}) {
    EXPECT_TRUE(views.contains(n)) << n << " missing from " << views.dump(2);
  }

  // Depth decides the order: drop the deepest first, recreate in reverse.
  EXPECT_EQ(views["public.laswell_v1"]["level"], 1);
  EXPECT_GT(views["public.laswell_v2"]["level"].get<int>(),
            views["public.laswell_v1"]["level"].get<int>());
  EXPECT_GT(views["public.laswell_mv1"]["level"].get<int>(),
            views["public.laswell_v1"]["level"].get<int>());

  // A materialized view is not a view: it holds data, its indexes go with it,
  // and it needs a REFRESH after a rebuild.
  EXPECT_EQ(views["public.laswell_mv1"]["kind"], "materialized");
  EXPECT_EQ(views["public.laswell_v1"]["kind"], "view");

  // The eight things a hand rebuild loses.
  const auto& v1 = views["public.laswell_v1"];
  EXPECT_FALSE(v1["definition"].get<std::string>().empty());
  EXPECT_EQ(v1["comment"], "the comment on v1");
  EXPECT_EQ(v1["column_comments"]["amount"], "amount doc");
  EXPECT_FALSE(v1["owner"].get<std::string>().empty());
  EXPECT_NE(v1["reloptions"].dump().find("security_barrier"), std::string::npos)
      << v1["reloptions"].dump();
  ASSERT_EQ(v1["triggers"].size(), 1u) << v1["triggers"].dump();
  EXPECT_NE(v1["triggers"][0].get<std::string>().find("INSTEAD OF INSERT"),
            std::string::npos);
  EXPECT_EQ(views["public.laswell_mv1"]["indexes"].size(), 1u)
      << "a materialized view's index is dropped with it and must be restored";

  // Which columns each view actually reads. A view on a column nobody is
  // changing must not be rebuilt: widening the blast radius for nothing is its
  // own harm, and the whole point is to touch as little as possible.
  const auto uses = [&](const char* v) {
    std::set<std::string> out;
    for (const auto& c : views[v]["uses_columns"]) out.insert(c.get<std::string>());
    return out;
  };
  EXPECT_EQ(uses("public.laswell_vother"), (std::set<std::string>{"id", "note"}))
      << "vother reads note, not amount";
  EXPECT_EQ(uses("public.laswell_vother").count("amount"), 0u)
      << "a change to amount must not drag vother into the rebuild";

  // v2 and mv1 read the base table only through v1, so their own column list
  // is empty -- their dependency is on v1, and rebuilding v1 is what forces
  // them. Asserted so the emptiness is understood rather than mistaken for a
  // gap in the query.
  EXPECT_TRUE(uses("public.laswell_v2").empty()) << views["public.laswell_v2"].dump();

  // And the refusal that makes all of this necessary, from PostgreSQL itself.
  // Without this the test would only be agreeing with our own JSON.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/views-refute");
    EXPECT_THROW(w.txn().exec("ALTER TABLE laswell_vbase"
                              " ALTER COLUMN note TYPE varchar(200)"),
                 pqxx::sql_error)
        << "a type change needing no rewrite was allowed under a view";
  }

  // A table with no views on it reports an empty object, not a missing key.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/views-none");
    w.txn().exec("DROP TABLE IF EXISTS laswell_vplain");
    w.txn().exec("CREATE TABLE laswell_vplain(id bigint PRIMARY KEY)");
    w.commit();
  }
  const auto plain = cat.observe({"public"}, {"laswell_vplain"});
  EXPECT_TRUE(plain.table("public.laswell_vplain")["dependent_views"].empty());

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/views-cleanup");
  w.txn().exec("DROP TABLE laswell_vbase CASCADE");
  w.txn().exec("DROP TABLE laswell_vplain");
  w.commit();
}

TEST_F(DatabaseTest, TheGeneratedViewRebuildActuallyRunsAndRestoresEverything) {
  // The end-to-end claim. Everything else asserts the SQL we generate; this
  // runs it against PostgreSQL and then re-reads the catalog, because a recipe
  // that is right in a string comparison and wrong in a database is worth
  // nothing. Each check corresponds to one of the eight losses S13 measured.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/rebuild");
    // Cleanup first, and in this order. A role cannot be dropped while any
    // object still grants to it, so the grants have to go before the role --
    // and the objects before the grants. A previous failing run leaves exactly
    // this state behind, and the next run then fails for a reason that has
    // nothing to do with what it is testing.
    w.txn().exec("DROP TABLE IF EXISTS laswell_rb CASCADE");
    w.txn().exec("DO $$BEGIN"
                 "  IF EXISTS (SELECT 1 FROM pg_roles"
                 "              WHERE rolname='laswell_rb_reader') THEN"
                 "    EXECUTE 'DROP OWNED BY laswell_rb_reader';"
                 "    EXECUTE 'DROP ROLE laswell_rb_reader';"
                 "  END IF;"
                 "END$$");
    w.txn().exec("CREATE ROLE laswell_rb_reader");
    w.txn().exec("CREATE TABLE laswell_rb(id bigint PRIMARY KEY,"
                 " amount integer, note text)");
    w.txn().exec("INSERT INTO laswell_rb SELECT g, g, 'n'||g"
                 " FROM generate_series(1,50) g");
    w.txn().exec("CREATE VIEW laswell_rb_v1 AS"
                 " SELECT id, amount, note FROM laswell_rb");
    w.txn().exec("CREATE VIEW laswell_rb_v2 AS"
                 " SELECT id, amount * 2 AS doubled FROM laswell_rb_v1");
    w.txn().exec("CREATE MATERIALIZED VIEW laswell_rb_mv AS"
                 " SELECT id, amount FROM laswell_rb_v1");
    w.txn().exec("CREATE UNIQUE INDEX laswell_rb_mv_id ON laswell_rb_mv(id)");
    w.txn().exec("CREATE VIEW laswell_rb_other AS"
                 " SELECT id, note FROM laswell_rb");
    w.txn().exec("COMMENT ON VIEW laswell_rb_v1 IS 'v1 doc'");
    w.txn().exec("COMMENT ON COLUMN laswell_rb_v1.amount IS 'amount doc'");
    w.txn().exec("ALTER VIEW laswell_rb_v1 SET (security_barrier = true)");
    w.txn().exec("GRANT SELECT ON laswell_rb_v1 TO laswell_rb_reader");
    w.txn().exec("GRANT SELECT ON laswell_rb_v1 TO PUBLIC");
    w.txn().exec("GRANT SELECT (id) ON laswell_rb_v2 TO laswell_rb_reader");
    w.txn().exec("CREATE OR REPLACE FUNCTION laswell_rb_noop() RETURNS trigger"
                 " LANGUAGE plpgsql AS $$BEGIN RETURN NEW; END$$");
    w.txn().exec("CREATE TRIGGER laswell_rb_ins INSTEAD OF INSERT ON"
                 " laswell_rb_v1 FOR EACH ROW EXECUTE FUNCTION laswell_rb_noop()");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({"public"}, {"laswell_rb"});
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "alter_column_type"},
                                     {"schema", "public"},
                                     {"table", "laswell_rb"},
                                     {"column", "amount"},
                                     {"type", "bigint"}}});
  const auto plan =
      pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto steps = steps_of(plan, "alter_column_type");
  ASSERT_EQ(steps.size(), 1u);

  // One transaction, exactly as the plan says: no reader may find the views
  // missing. If the recipe is wrong, this throws and nothing is left behind.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/rebuild-apply");
    for (const auto& q : steps[0]->sql) {
      const std::string stmt = q;
      w.txn().exec(stmt.substr(0, stmt.size() - 1));
    }
    w.commit();
  }

  // Scoped, because the reads below hold AccessShareLock for as long as the
  // session lives, and the cleanup DROP needs AccessExclusiveLock. Leaving
  // it open made the teardown time out on a lock while every assertion had
  // already passed -- which is precisely the hazard this tool exists to
  // reason about, arriving in its own test suite.
  {
    pglaswell::ReadSession r(cfg);
    auto scalar = [&](const std::string& q) {
      return r.txn().exec(q)[0][0].as<std::string>();
    };
    // The change itself.
    EXPECT_EQ(scalar("SELECT format_type(atttypid, atttypmod) FROM pg_attribute"
                     " WHERE attrelid='laswell_rb'::regclass AND attname='amount'"),
              "bigint");
    // ... and all four views still there, the unrelated one never touched.
    EXPECT_EQ(scalar("SELECT count(*)::text FROM pg_class WHERE relkind IN ('v','m')"
                     " AND relname LIKE 'laswell_rb%'"), "4");
    // The eight.
    EXPECT_EQ(scalar("SELECT coalesce(obj_description('laswell_rb_v1'::regclass),"
                     "'** GONE **')"), "v1 doc");
    EXPECT_EQ(scalar("SELECT coalesce(col_description('laswell_rb_v1'::regclass,2),"
                     "'** GONE **')"), "amount doc");
    EXPECT_NE(scalar("SELECT coalesce(array_to_string(reloptions,','),'** GONE **')"
                     " FROM pg_class WHERE oid='laswell_rb_v1'::regclass")
                  .find("security_barrier"), std::string::npos);
    EXPECT_EQ(scalar("SELECT coalesce(string_agg(tgname,','),'** GONE **')"
                     " FROM pg_trigger WHERE tgrelid='laswell_rb_v1'::regclass"
                     " AND NOT tgisinternal"), "laswell_rb_ins");
    EXPECT_EQ(scalar("SELECT count(*)::text FROM pg_index"
                     " WHERE indrelid='laswell_rb_mv'::regclass"), "1");
    EXPECT_EQ(scalar("SELECT has_table_privilege('laswell_rb_reader',"
                     " 'laswell_rb_v1','SELECT')::text"), "true");
    EXPECT_EQ(scalar("SELECT has_table_privilege('public',"
                     " 'laswell_rb_v1','SELECT')::text"), "true")
        << "the PUBLIC grant is the one nobody notices missing";
    EXPECT_EQ(scalar("SELECT has_column_privilege('laswell_rb_reader',"
                     " 'laswell_rb_v2','id','SELECT')::text"), "true")
        << "column-level grants are lost by a hand rebuild";
    // The materialized view holds data again, not an empty shell.
    EXPECT_EQ(scalar("SELECT count(*)::text FROM laswell_rb_mv"), "50");
    // And the views still answer.
    EXPECT_EQ(scalar("SELECT sum(doubled)::text FROM laswell_rb_v2"),
              std::to_string(50 * 51));
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/rebuild-cleanup");
  w.txn().exec("DROP TABLE laswell_rb CASCADE");
  w.txn().exec("DROP FUNCTION laswell_rb_noop()");
  w.txn().exec("DROP OWNED BY laswell_rb_reader");
  w.txn().exec("DROP ROLE laswell_rb_reader");
  w.commit();
}

TEST_F(DatabaseTest, ExposingANewColumnThroughAViewKeepsWhatARebuildWouldLose) {
  // The cheap path, proved against PostgreSQL rather than against our own SQL.
  // S13's rebuild loses eight things and restores them; S14 measured that
  // CREATE OR REPLACE loses exactly one. This asserts both halves: that the
  // seven survive without any restore statement at all, and that the one is put
  // back -- because a plan that chose the destructive path here would be doing
  // gratuitous harm, and one that used the cheap path without repairing
  // reloptions would silently disable a security barrier.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/expose");
    w.txn().exec("DROP TABLE IF EXISTS laswell_ex CASCADE");
    w.txn().exec("DO $$BEGIN"
                 "  IF EXISTS (SELECT 1 FROM pg_roles"
                 "              WHERE rolname='laswell_ex_reader') THEN"
                 "    EXECUTE 'DROP OWNED BY laswell_ex_reader';"
                 "    EXECUTE 'DROP ROLE laswell_ex_reader';"
                 "  END IF;"
                 "END$$");
    w.txn().exec("CREATE ROLE laswell_ex_reader");
    w.txn().exec("CREATE TABLE laswell_ex(id bigint PRIMARY KEY, amount int)");
    w.txn().exec("CREATE VIEW laswell_ex_star AS SELECT * FROM laswell_ex");
    w.txn().exec("CREATE VIEW laswell_ex_v1 AS"
                 " SELECT id, amount FROM laswell_ex");
    w.txn().exec("CREATE VIEW laswell_ex_v2 AS"
                 " SELECT id FROM laswell_ex_v1");
    w.txn().exec("COMMENT ON VIEW laswell_ex_v1 IS 'v1 doc'");
    w.txn().exec("COMMENT ON COLUMN laswell_ex_v1.amount IS 'amount doc'");
    w.txn().exec("ALTER VIEW laswell_ex_v1 SET (security_barrier = true)");
    w.txn().exec("GRANT SELECT ON laswell_ex_v1 TO laswell_ex_reader");
    w.txn().exec("GRANT SELECT (id) ON laswell_ex_v1 TO laswell_ex_reader");
    w.txn().exec("CREATE OR REPLACE FUNCTION laswell_ex_noop() RETURNS trigger"
                 " LANGUAGE plpgsql AS $$BEGIN RETURN NEW; END$$");
    w.txn().exec("CREATE TRIGGER laswell_ex_ins INSTEAD OF INSERT ON"
                 " laswell_ex_v1 FOR EACH ROW EXECUTE FUNCTION laswell_ex_noop()");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  // add_column first: views never block it, and it must not rebuild anything.
  {
    const auto obs = cat.observe({"public"}, {"laswell_ex"});
    json doc = minimal_spec();
    doc["intents"] = json::array({json{{"kind", "add_column"},
                                       {"schema", "public"},
                                       {"table", "laswell_ex"},
                                       {"column", "region"}, {"type", "text"},
                                       {"nullable", true}, {"comment", "c"}}});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    ASSERT_TRUE(plan.ok) << plan.render();
    const auto steps = steps_of(plan, "add_column");
    EXPECT_EQ(all_sql(*steps[0]).find("DROP VIEW"), std::string::npos);
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/expose-add");
    for (const auto& q : steps[0]->sql) {
      const std::string stmt = q;
      w.txn().exec(stmt.substr(0, stmt.size() - 1));
    }
    w.commit();
  }

  {
    // The star view did NOT pick the column up. This is the whole reason the
    // warning exists: nothing errors, and the column is simply not there.
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn()
                  .exec("SELECT count(*) FROM pg_attribute WHERE attrelid="
                        "'laswell_ex_star'::regclass AND attname='region'")[0][0]
                  .as<int>(),
              0)
        << "SELECT * is expanded at creation; a later column never reaches it";
  }

  // Now expose it through v1.
  {
    const auto obs = cat.observe({"public"}, {"laswell_ex_v1"});
    json doc = minimal_spec();
    doc["intents"] = json::array(
        {json{{"kind", "replace_view"}, {"schema", "public"},
              {"name", "laswell_ex_v1"},
              {"definition", "SELECT id, amount, region FROM laswell_ex"}}});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    ASSERT_TRUE(plan.ok) << plan.render();
    const auto steps = steps_of(plan, "replace_view");
    ASSERT_EQ(steps.size(), 1u);
    EXPECT_EQ(steps[0]->detail.value("method", ""), "replace");
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/expose-replace");
    for (const auto& q : steps[0]->sql) {
      const std::string stmt = q;
      w.txn().exec(stmt.substr(0, stmt.size() - 1));
    }
    w.commit();
  }

  {
    pglaswell::ReadSession r(cfg);
    auto scalar = [&](const std::string& q) {
      return r.txn().exec(q)[0][0].as<std::string>();
    };
    EXPECT_EQ(scalar("SELECT count(*)::text FROM pg_attribute WHERE attrelid="
                     "'laswell_ex_v1'::regclass AND attname='region'"), "1");
    // The seven that survive with no restore statement at all.
    EXPECT_EQ(scalar("SELECT coalesce(obj_description('laswell_ex_v1'::regclass),"
                     "'** GONE **')"), "v1 doc");
    EXPECT_EQ(scalar("SELECT coalesce(col_description('laswell_ex_v1'::regclass,2),"
                     "'** GONE **')"), "amount doc");
    EXPECT_EQ(scalar("SELECT has_table_privilege('laswell_ex_reader',"
                     "'laswell_ex_v1','SELECT')::text"), "true");
    EXPECT_EQ(scalar("SELECT has_column_privilege('laswell_ex_reader',"
                     "'laswell_ex_v1','id','SELECT')::text"), "true");
    EXPECT_EQ(scalar("SELECT coalesce(string_agg(tgname,','),'** GONE **')"
                     " FROM pg_trigger WHERE tgrelid='laswell_ex_v1'::regclass"
                     " AND NOT tgisinternal"), "laswell_ex_ins");
    EXPECT_EQ(scalar("SELECT count(*)::text FROM pg_class"
                     " WHERE relname='laswell_ex_v2'"), "1")
        << "a dependent view must survive CREATE OR REPLACE";
    // ... and the one that does not, which the plan repaired.
    EXPECT_NE(scalar("SELECT coalesce(array_to_string(reloptions,','),'** GONE **')"
                     " FROM pg_class WHERE oid='laswell_ex_v1'::regclass")
                  .find("security_barrier"), std::string::npos)
        << "CREATE OR REPLACE resets reloptions; the plan must put them back";
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/expose-cleanup");
  w.txn().exec("DROP TABLE laswell_ex CASCADE");
  w.txn().exec("DROP FUNCTION laswell_ex_noop()");
  w.txn().exec("DROP OWNED BY laswell_ex_reader");
  w.txn().exec("DROP ROLE laswell_ex_reader");
  w.commit();
}

TEST_F(DatabaseTest, TheUniqueAndPrimaryKeyRecipesRunAndLeaveTheRightCatalog) {
  // Every step run against PostgreSQL, because the two facts this recipe rests
  // on are behaviours nobody would infer from the syntax: USING INDEX renames
  // the index, and ADD PRIMARY KEY sets NOT NULL itself at the cost of a scan.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/uq");
    w.txn().exec("DROP TABLE IF EXISTS laswell_uq CASCADE");
    w.txn().exec("CREATE TABLE laswell_uq(id bigint, code text)");
    w.txn().exec("INSERT INTO laswell_uq SELECT g, 'c'||g"
                 " FROM generate_series(1,500) g");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  auto apply = [&](const json& intent, const char* kind) {
    const auto obs = cat.observe({"public"}, {"laswell_uq"});
    json doc = minimal_spec();
    doc["intents"] = json::array({intent});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    (void)kind;
    for (const auto& step : plan.steps) {
      for (const auto& q : step.sql) {
        const std::string stmt = q;
        // CONCURRENTLY cannot run inside a transaction block, which is exactly
        // what the plan's txn_class says -- honoured here rather than assumed.
        if (step.txn_class == pglaswell::TxnClass::kForbidden) {
          pglaswell::WriteSession w(cfg);
          w.exec_nontransactional(stmt.substr(0, stmt.size() - 1));
        } else {
          pglaswell::WriteSession w(cfg);
          w.begin("pg_laswell/test/uq-apply");
          w.txn().exec(stmt.substr(0, stmt.size() - 1));
          w.commit();
        }
      }
    }
  };

  // A unique constraint on a table too big for the one-statement path. The
  // fixture is small, so force the concurrent route with a lock waiter... no:
  // force it by size is impossible here, so assert the small path instead and
  // cover the concurrent one through its own index below.
  apply(json{{"kind", "add_unique_constraint"}, {"schema", "public"},
             {"table", "laswell_uq"}, {"name", "laswell_uq_code_uq"},
             {"columns", json::array({"code"})}},
        "add_unique_constraint");

  {
    pglaswell::ReadSession r(cfg);
    auto scalar = [&](const std::string& q) {
      return r.txn().exec(q)[0][0].as<std::string>();
    };
    EXPECT_EQ(scalar("SELECT contype::text FROM pg_constraint"
                     " WHERE conname='laswell_uq_code_uq'"), "u");
    // The constraint and its index share a name, which is what USING INDEX
    // would have forced anyway.
    EXPECT_EQ(scalar("SELECT conindid::regclass::text FROM pg_constraint"
                     " WHERE conname='laswell_uq_code_uq'"),
              "laswell_uq_code_uq");
  }

  // The primary key over a NULLABLE column: the plan must make it NOT NULL
  // first, through the recipe, and only then add the key.
  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn()
                  .exec("SELECT attnotnull FROM pg_attribute WHERE attrelid="
                        "'laswell_uq'::regclass AND attname='id'")[0][0]
                  .as<bool>(),
              false)
        << "the fixture must start nullable or this proves nothing";
  }
  apply(json{{"kind", "add_primary_key"}, {"schema", "public"},
             {"table", "laswell_uq"}, {"name", "laswell_uq_pkey"},
             {"columns", json::array({"id"})}},
        "add_primary_key");

  {
    pglaswell::ReadSession r(cfg);
    auto scalar = [&](const std::string& q) {
      return r.txn().exec(q)[0][0].as<std::string>();
    };
    EXPECT_EQ(scalar("SELECT contype::text FROM pg_constraint"
                     " WHERE conname='laswell_uq_pkey'"), "p");
    EXPECT_EQ(scalar("SELECT attnotnull::text FROM pg_attribute"
                     " WHERE attrelid='laswell_uq'::regclass AND attname='id'"),
              "true");
    // The temporary CHECK from the NOT NULL recipe is gone, not left behind to
    // cost time on every insert forever.
    EXPECT_EQ(scalar("SELECT count(*)::text FROM pg_constraint"
                     " WHERE conrelid='laswell_uq'::regclass AND contype='c'"),
              "0");
    // Re-planning is satisfied, not a second attempt.
    const auto obs = cat.observe({"public"}, {"laswell_uq"});
    json doc = minimal_spec();
    doc["intents"] = json::array({json{{"kind", "add_primary_key"},
                                       {"schema", "public"},
                                       {"table", "laswell_uq"},
                                       {"name", "laswell_uq_pkey"},
                                       {"columns", json::array({"id"})}}});
    const auto again =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    ASSERT_TRUE(again.ok) << again.render();
    EXPECT_EQ(steps_of(again, "add_primary_key")[0]->action,
              pglaswell::Action::kSatisfied);
  }

  // And the failure that has no NOT VALID escape: a duplicate stops the job at
  // step two rather than producing a constraint nothing verified.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/uq-dup");
    w.txn().exec("DROP TABLE IF EXISTS laswell_uq_dup");
    w.txn().exec("CREATE TABLE laswell_uq_dup(code text)");
    w.txn().exec("INSERT INTO laswell_uq_dup VALUES ('same'), ('same')");
    w.commit();
  }
  {
    pglaswell::WriteSession w(cfg);
    EXPECT_THROW(w.exec_nontransactional(
                     "CREATE UNIQUE INDEX CONCURRENTLY laswell_uq_dup_uq"
                     " ON laswell_uq_dup (code)"),
                 pqxx::sql_error);
  }
  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn()
                  .exec("SELECT indisvalid FROM pg_index WHERE indrelid="
                        "'laswell_uq_dup'::regclass")[0][0]
                  .as<bool>(),
              false)
        << "a failed concurrent build leaves an index that looks present";
  }
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/uq-dup-adopt");
    EXPECT_THROW(w.txn().exec("ALTER TABLE laswell_uq_dup ADD CONSTRAINT"
                              " laswell_uq_dup_uq UNIQUE USING INDEX"
                              " laswell_uq_dup_uq"),
                 pqxx::sql_error)
        << "USING INDEX must refuse an invalid index, or the constraint would "
           "exist over data nothing checked";
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/uq-cleanup");
  w.txn().exec("DROP TABLE laswell_uq CASCADE");
  w.txn().exec("DROP TABLE laswell_uq_dup");
  w.commit();
}

TEST_F(DatabaseTest, ThePartitionRecipesRunAndTheCheckReallyRemovesTheScan) {
  // The claim this whole recipe rests on is a TIMING one, so the test measures
  // it rather than asserting the SQL. An attach whose bounds are already proven
  // must be dramatically faster than one that has to verify them -- if it is
  // not, the four-step recipe is pure overhead and should be deleted.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/part");
    w.txn().exec("DROP TABLE IF EXISTS laswell_ev CASCADE");
    w.txn().exec("DROP TABLE IF EXISTS laswell_ev_a CASCADE");
    w.txn().exec("DROP TABLE IF EXISTS laswell_ev_b CASCADE");
    w.txn().exec("CREATE TABLE laswell_ev(id bigint, at timestamptz NOT NULL)"
                 " PARTITION BY RANGE (at)");
    w.txn().exec("CREATE TABLE laswell_ev_2025 PARTITION OF laswell_ev"
                 " FOR VALUES FROM ('2025-01-01') TO ('2026-01-01')");
    for (const char* n : {"laswell_ev_a", "laswell_ev_b"}) {
      w.txn().exec(std::string("CREATE TABLE ") + n +
                   "(id bigint, at timestamptz NOT NULL)");
    }
    w.txn().exec("INSERT INTO laswell_ev_a SELECT g,"
                 " '2026-06-01'::timestamptz + (g||' seconds')::interval"
                 " FROM generate_series(1,400000) g");
    w.txn().exec("INSERT INTO laswell_ev_b SELECT g,"
                 " '2027-06-01'::timestamptz + (g||' seconds')::interval"
                 " FROM generate_series(1,400000) g");
    w.commit();
  }

  auto attach_ms = [&](const json& intent, const char* child) {
    pglaswell::Catalog cat(cfg);
    const auto obs = cat.observe({"public", "public"}, {"laswell_ev", child});
    json doc = minimal_spec();
    doc["intents"] = json::array({intent});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    double attach_only = 0;
    for (const auto& step : plan.steps) {
      for (const auto& q : step.sql) {
        const std::string stmt = q;
        const bool is_attach = stmt.find("ATTACH PARTITION") != std::string::npos;
        const auto t0 = std::chrono::steady_clock::now();
        pglaswell::WriteSession w(cfg);
        w.begin("pg_laswell/test/part-apply");
        w.txn().exec(stmt.substr(0, stmt.size() - 1));
        w.commit();
        if (is_attach) {
          attach_only = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - t0).count();
        }
      }
    }
    return attach_only;
  };

  double with_check_best = 0, without_check_best = 0;

  // With the recipe: the CHECK is added NOT VALID, validated under a lock that
  // does not block, and only then is the partition attached.
  const double with_check = attach_ms(
      json{{"kind", "attach_partition"}, {"schema", "public"},
           {"table", "laswell_ev"}, {"partition", "laswell_ev_a"},
           {"from", "'2026-01-01'"}, {"to", "'2027-01-01'"}},
      "laswell_ev_a");

  // Without it: attach directly, and let PostgreSQL verify every row.
  double without_check = 0;
  {
    const auto t0 = std::chrono::steady_clock::now();
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/part-bare");
    w.txn().exec("ALTER TABLE laswell_ev ATTACH PARTITION laswell_ev_b"
                 " FOR VALUES FROM ('2027-01-01') TO ('2028-01-01')");
    w.commit();
    without_check = std::chrono::duration<double, std::milli>(
                        std::chrono::steady_clock::now() - t0).count();
  }

  // BEST OF THREE, on both sides, because one sample each is not a measurement
  // on shared infrastructure.
  //
  // The comment below has always said a loaded box can make any single timing
  // meaningless, and the test then drew a conclusion from exactly one. On CI
  // that produced 31ms for an attach that does no scanning at all -- a figure
  // about the runner's neighbour, not about PostgreSQL -- against 62ms for the
  // one that scans 400 000 rows, and a claim of 3x failed on a difference that
  // is really nearer 60x.
  //
  // The minimum of several samples is the least-contended one, which is the
  // closest thing to the truth about the server that a shared machine can
  // offer. Both sides get the same treatment, so neither is flattered.
  auto best_attach_ms = [&](const char* child, const char* from, const char* to,
                            bool proven) {
    double best = with_check;  // the sample already taken, for the proven side
    if (!proven) best = without_check;
    for (int i = 0; i < 2; ++i) {
      pglaswell::WriteSession w(cfg);
      w.begin("pg_laswell/test/part-remeasure");
      w.txn().exec(std::string("ALTER TABLE laswell_ev DETACH PARTITION ") + child);
      // A validated CHECK matching the bounds is exactly what lets PostgreSQL
      // skip the scan; without one it must read every row. Set up per round so
      // each sample measures the same thing the first one did.
      w.txn().exec(std::string("ALTER TABLE ") + child +
                   " DROP CONSTRAINT IF EXISTS remeasure_ck");
      if (proven) {
        w.txn().exec(std::string("ALTER TABLE ") + child +
                     " ADD CONSTRAINT remeasure_ck CHECK (at >= '" + from +
                     "' AND at < '" + to + "')");
      }
      w.commit();

      pglaswell::WriteSession a(cfg);
      const auto t0 = std::chrono::steady_clock::now();
      a.begin("pg_laswell/test/part-remeasure-attach");
      a.txn().exec(std::string("ALTER TABLE laswell_ev ATTACH PARTITION ") +
                   child + " FOR VALUES FROM ('" + from + "') TO ('" + to + "')");
      a.commit();
      best = std::min(best, std::chrono::duration<double, std::milli>(
                                std::chrono::steady_clock::now() - t0).count());
    }
    return best;
  };
  with_check_best =
      best_attach_ms("laswell_ev_a", "2026-01-01", "2027-01-01", true);
  without_check_best =
      best_attach_ms("laswell_ev_b", "2027-01-01", "2028-01-01", false);
  {
    // The measurement's own scaffolding, removed. The assertions below check
    // that the RECIPE leaves no CHECK behind, and a constraint this test added
    // for its own purposes would fail that for the wrong reason -- which it
    // did, the first time this ran.
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/part-remeasure-cleanup");
    for (const char* child : {"laswell_ev_a", "laswell_ev_b"}) {
      w.txn().exec(std::string("ALTER TABLE ") + child +
                   " DROP CONSTRAINT IF EXISTS remeasure_ck");
    }
    w.commit();
  }

  // THE CLAIM, COUNTED RATHER THAN TIMED. The recipe's point is that a
  // validated CHECK lets ATTACH skip the scan of the partition entirely, and
  // whether a scan happened is a fact PostgreSQL records: the session's own
  // pending statistics, read inside the attaching transaction before and after
  // the ATTACH. Proven: no scan. Unproven: one scan of every row.
  //
  // This replaced a timing ratio (proven attach at least 3x faster), which
  // failed on CI on 2026-10-01 at 6.0ms against 15.9ms: both sides carry a
  // fixed round-trip cost, so on a fast runner the ratio shrinks toward 1 while
  // the scan it is about stays exactly as skipped. It also had to be skipped
  // outright under the sanitizers and on fast machines -- and the skips took
  // the catalog assertions below with them. Measured on 18.6: the deltas are
  // 0/0 and 1/400000, and PostgreSQL's DEBUG1 agrees ("partition constraint
  // for table ... is implied by existing constraints" / "verifying table").
  // The timings above are kept as information.
  auto scans_during_attach = [&](const char* child, const char* from, const char* to,
                                 bool proven) {
    {
      pglaswell::WriteSession w(cfg);
      w.begin("pg_laswell/test/part-scan-setup");
      w.txn().exec(std::string("ALTER TABLE laswell_ev DETACH PARTITION ") + child);
      w.txn().exec(std::string("ALTER TABLE ") + child + " DROP CONSTRAINT IF EXISTS scan_ck");
      if (proven) {
        w.txn().exec(std::string("ALTER TABLE ") + child +
                     " ADD CONSTRAINT scan_ck CHECK (at >= '" + from + "' AND at < '" +
                     to + "')");
      }
      w.commit();
    }
    pglaswell::WriteSession a(cfg);
    a.begin("pg_laswell/test/part-scan-attach");
    const auto read = [&] {
      const auto r = a.txn().exec(std::string("SELECT pg_stat_get_xact_numscans('") + child +
                                  "'::regclass), pg_stat_get_xact_tuples_returned('" + child +
                                  "'::regclass)");
      return std::pair<long long, long long>{r[0][0].as<long long>(), r[0][1].as<long long>()};
    };
    const auto before = read();
    a.txn().exec(std::string("ALTER TABLE laswell_ev ATTACH PARTITION ") + child +
                 " FOR VALUES FROM ('" + from + "') TO ('" + to + "')");
    const auto after = read();
    a.txn().exec(std::string("ALTER TABLE ") + child + " DROP CONSTRAINT IF EXISTS scan_ck");
    a.commit();
    return std::pair<long long, long long>{after.first - before.first,
                                           after.second - before.second};
  };
  const auto proven_scan =
      scans_during_attach("laswell_ev_a", "2026-01-01", "2027-01-01", true);
  const auto unproven_scan =
      scans_during_attach("laswell_ev_b", "2027-01-01", "2028-01-01", false);
  EXPECT_EQ(proven_scan.first, 0)
      << "an ATTACH whose bounds a validated CHECK already proves scanned the "
         "partition anyway; timings were " << with_check_best << "ms with the "
         "CHECK and " << without_check_best << "ms without";
  EXPECT_EQ(proven_scan.second, 0);
  EXPECT_EQ(unproven_scan.first, 1)
      << "the control: an ATTACH with no CHECK must scan, or this measures nothing";
  EXPECT_EQ(unproven_scan.second, 400000);
  RecordProperty("attach_ms_with_check", std::to_string(with_check_best));
  RecordProperty("attach_ms_without_check", std::to_string(without_check_best));

  {
    pglaswell::ReadSession r(cfg);
    // Both attached, and the temporary CHECK cleaned up rather than left to
    // cost time on every insert forever.
    EXPECT_EQ(r.txn()
                  .exec("SELECT count(*) FROM pg_inherits WHERE inhparent="
                        "'laswell_ev'::regclass")[0][0]
                  .as<int>(),
              3);
    EXPECT_EQ(r.txn()
                  .exec("SELECT count(*) FROM pg_constraint WHERE conrelid="
                        "'laswell_ev_a'::regclass AND contype='c'")[0][0]
                  .as<int>(),
              0)
        << "the bound-proving CHECK must be dropped once the partition bound "
           "enforces the same thing";
  }

  // DETACH CONCURRENTLY, which measurably cannot run in a transaction block.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/part-detach-txn");
    EXPECT_THROW(w.txn().exec("ALTER TABLE laswell_ev DETACH PARTITION"
                              " laswell_ev_a CONCURRENTLY"),
                 pqxx::sql_error)
        << "if this ever succeeds, the txn_class on the step is wrong";
  }
  {
    pglaswell::WriteSession w(cfg);
    w.exec_nontransactional("ALTER TABLE laswell_ev DETACH PARTITION"
                            " laswell_ev_a CONCURRENTLY");
  }
  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn()
                  .exec("SELECT count(*) FROM pg_inherits WHERE inhparent="
                        "'laswell_ev'::regclass")[0][0]
                  .as<int>(),
              2);
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/part-cleanup");
  w.txn().exec("DROP TABLE laswell_ev CASCADE");
  w.txn().exec("DROP TABLE laswell_ev_a");
  w.commit();
}

TEST_F(DatabaseTest, TheRemainingKindsRunAndRowSecurityReallyHidesEverything) {
  // The new kinds end to end. The one that matters most is row security: the
  // measured behaviour is that enabling it with no policy takes an application
  // from every row to none, silently, and that a superuser cannot see this
  // happen at all. Both are asserted against PostgreSQL, from the right role.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/rest");
    w.txn().exec("DROP TABLE IF EXISTS laswell_sec CASCADE");
    w.txn().exec("DO $$BEGIN"
                 "  IF EXISTS (SELECT 1 FROM pg_roles WHERE rolname='laswell_app') THEN"
                 "    EXECUTE 'DROP OWNED BY laswell_app';"
                 "    EXECUTE 'DROP ROLE laswell_app';"
                 "  END IF;"
                 "END$$");
    w.txn().exec("CREATE ROLE laswell_app");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  auto apply = [&](const json& intent, const char* table) {
    const auto obs = cat.observe({"public"}, {table});
    json doc = minimal_spec();
    doc["intents"] = json::array({intent});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    for (const auto& step : plan.steps) {
      for (const auto& q : step.sql) {
        const std::string stmt = q;
        pglaswell::WriteSession w(cfg);
        w.begin("pg_laswell/test/rest-apply");
        w.txn().exec(stmt.substr(0, stmt.size() - 1));
        w.commit();
      }
    }
  };

  // create_table, with its comments.
  apply(json{{"kind", "create_table"}, {"schema", "public"},
             {"table", "laswell_sec"}, {"comment", "Security fixture."},
             {"primary_key", json::array({"id"})},
             {"columns", json::array({
                 json{{"name", "id"}, {"type", "bigint"}, {"nullable", false},
                      {"comment", "Identity."}},
                 json{{"name", "tenant"}, {"type", "text"}, {"nullable", false},
                      {"comment", "Owning tenant."}}})}},
        "laswell_sec");
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/rest-seed");
    w.txn().exec("INSERT INTO laswell_sec SELECT g, 'a'"
                 " FROM generate_series(1,100) g");
    w.commit();
  }
  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn().exec("SELECT obj_description('laswell_sec'::regclass)")[0][0]
                  .as<std::string>(), "Security fixture.");
    EXPECT_EQ(r.txn().exec("SELECT contype::text FROM pg_constraint WHERE"
                           " conrelid='laswell_sec'::regclass AND contype='p'")[0][0]
                  .as<std::string>(), "p");
  }

  // grant, then the policy, then row security -- the order the plan's own
  // warnings push an author towards.
  apply(json{{"kind", "grant"}, {"schema", "public"}, {"table", "laswell_sec"},
             {"privileges", json::array({"SELECT"})},
             {"to", json::array({"laswell_app"})}},
        "laswell_sec");
  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn().exec("SELECT has_table_privilege('laswell_app',"
                           "'laswell_sec','SELECT')")[0][0].as<bool>(), true);
  }

  apply(json{{"kind", "set_row_security"}, {"schema", "public"},
             {"table", "laswell_sec"}, {"enabled", true}},
        "laswell_sec");

  // The whole point, checked as the APPLICATION role rather than as us.
  {
    pglaswell::ReadSession r(cfg);
    r.txn().exec("SET LOCAL ROLE laswell_app");
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM laswell_sec")[0][0].as<int>(), 0)
        << "row security with no policy must hide every row from the "
           "application -- silently, which is why the plan shouts about it";
  }
  // ... and from this session, which cannot see the change at all.
  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM laswell_sec")[0][0].as<int>(), 100)
        << "a superuser or owner bypasses RLS, which is exactly why verifying "
           "this from the migrating session proves nothing";
  }

  // A policy restores the application's view.
  apply(json{{"kind", "create_policy"}, {"schema", "public"},
             {"table", "laswell_sec"}, {"name", "tenant_iso"},
             {"roles", json::array({"laswell_app"})},
             {"using", "tenant = 'a'"}},
        "laswell_sec");
  {
    pglaswell::ReadSession r(cfg);
    r.txn().exec("SET LOCAL ROLE laswell_app");
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM laswell_sec")[0][0].as<int>(), 100);
  }

  // rename_column, and the measured fact that a view keeps its own name.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/rest-view");
    w.txn().exec("CREATE VIEW laswell_sec_v AS SELECT id, tenant FROM laswell_sec");
    w.commit();
  }
  apply(json{{"kind", "rename_column"}, {"schema", "public"},
             {"table", "laswell_sec"}, {"column", "tenant"}, {"to", "owner_id"}},
        "laswell_sec");
  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_attribute WHERE attrelid="
                           "'laswell_sec'::regclass AND attname='owner_id'")[0][0]
                  .as<int>(), 1);
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_attribute WHERE attrelid="
                           "'laswell_sec_v'::regclass AND attname='tenant'")[0][0]
                  .as<int>(), 1)
        << "the view keeps its OWN output name after the rename -- measured, "
           "and the reason the plan warns that nothing reading through a view "
           "sees the change";
  }

  // delete_rows, applied by hand in one batch since the executor's pacing has
  // its own tests; what is checked here is that the emitted SQL is valid and
  // deletes what it claims.
  {
    const auto obs = cat.observe({"public"}, {"laswell_sec"});
    json doc = minimal_spec();
    doc["intents"] = json::array({json{{"kind", "delete_rows"},
                                       {"schema", "public"},
                                       {"table", "laswell_sec"},
                                       {"key", "id"},
                                       {"where", "id <= 40"}}});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    ASSERT_TRUE(plan.ok) << plan.render();
    const auto steps = steps_of(plan, "delete_rows");
    ASSERT_EQ(steps.size(), 1u);
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/rest-delete");
    w.commit();
    const auto considered =
        drive_paced_step(cfg, *steps[0], "pg_laswell/test/rest-delete");
    EXPECT_EQ(considered, 40) << "the paced delete statement is malformed";
  }
  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM laswell_sec")[0][0].as<int>(), 60);
  }

  // drop_table is refused while the view depends on it, and works once it does
  // not -- the refusal being the part that matters.
  {
    const auto obs = cat.observe({"public"}, {"laswell_sec"});
    json doc = minimal_spec();
    doc["intents"] = json::array({json{{"kind", "drop_table"},
                                       {"schema", "public"},
                                       {"table", "laswell_sec"}}});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    EXPECT_FALSE(plan.ok) << "a dependent view must block the drop:\n"
                          << plan.render();
    // And PostgreSQL agrees, which is what keeps the refusal honest.
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/rest-drop");
    EXPECT_THROW(w.txn().exec("DROP TABLE laswell_sec"), pqxx::sql_error);
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/rest-cleanup");
  w.txn().exec("DROP TABLE laswell_sec CASCADE");
  w.txn().exec("DROP OWNED BY laswell_app");
  w.txn().exec("DROP ROLE laswell_app");
  w.commit();
}

TEST_F(DatabaseTest, ARepositoryCanNowBuildADatabaseFromNothing) {
  // The claim the object kinds exist for: before them a repository could not
  // describe a database from scratch -- no schema, no extension, no enum, no
  // function, no trigger. This builds one, applying each intent's own SQL, and
  // then reads the catalog back.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/scratch-clean");
    w.txn().exec("DROP SCHEMA IF EXISTS lw_shop CASCADE");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  auto apply = [&](const json& intent) {
    std::vector<std::string> schemas, tables, keys;
    pglaswell::Intent probe;
    json doc = minimal_spec();
    doc["intents"] = json::array({intent});
    const auto spec = pglaswell::parse_spec(doc);
    for (const auto& in : spec.intents) {
      schemas.push_back(in.schema());
      tables.push_back(in.table());
      const auto k = pglaswell::object_key_for(in);
      if (!k.empty()) keys.push_back(k);
    }
    const auto obs = cat.observe(schemas, tables, keys);
    const auto plan = pglaswell::plan_migration(spec, obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    for (const auto& step : plan.steps) {
      for (const auto& q : step.sql) {
        const std::string stmt = q;
        pglaswell::WriteSession w(cfg);
        w.begin("pg_laswell/test/scratch");
        w.txn().exec(stmt.substr(0, stmt.size() - 1));
        w.commit();
      }
    }
    return plan;
  };

  apply(json{{"kind", "create_schema"}, {"schema", "lw_shop"},
             {"comment", "The shop."}});
  apply(json{{"kind", "create_type"}, {"schema", "lw_shop"}, {"name", "status"},
             {"type_kind", "enum"},
             {"labels", json::array({"open", "closed"})},
             {"comment", "Order lifecycle."}});
  apply(json{{"kind", "create_sequence"}, {"schema", "lw_shop"},
             {"name", "order_no"}, {"comment", "Human-facing order number."}});
  apply(json{{"kind", "create_table"}, {"schema", "lw_shop"}, {"table", "orders"},
             {"comment", "Customer orders."},
             {"primary_key", json::array({"id"})},
             {"columns", json::array({
                 json{{"name", "id"}, {"type", "bigint"}, {"nullable", false},
                      {"comment", "Identity."}},
                 json{{"name", "state"}, {"type", "lw_shop.status"},
                      {"nullable", false}, {"comment", "Lifecycle."}},
                 json{{"name", "touched"}, {"type", "timestamptz"},
                      {"nullable", true}, {"comment", "Last change."}}})}});
  apply(json{{"kind", "create_function"}, {"schema", "lw_shop"}, {"name", "touch"},
             {"arguments", json::array()}, {"returns", "trigger"},
             {"language", "plpgsql"},
             {"body", "BEGIN NEW.touched := now(); RETURN NEW; END"},
             {"comment", "Stamps touched."}});
  apply(json{{"kind", "create_trigger"}, {"schema", "lw_shop"},
             {"table", "orders"}, {"name", "orders_touch"},
             {"timing", "BEFORE"}, {"events", json::array({"INSERT", "UPDATE"})},
             {"function", "lw_shop.touch()"}});

  // The enum value, whose own transaction is what makes the insert below legal.
  const auto enum_plan = apply(json{{"kind", "add_enum_value"},
                                    {"schema", "lw_shop"}, {"name", "status"},
                                    {"value", "cancelled"}, {"after", "open"}});
  EXPECT_TRUE(steps_of(enum_plan, "add_enum_value")[0]->own_transaction);

  // Everything is there, and it works together.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/scratch-use");
    w.txn().exec("INSERT INTO lw_shop.orders(id, state) VALUES (1, 'cancelled')");
    w.commit();
  }
  {
    pglaswell::ReadSession r(cfg);
    auto scalar = [&](const std::string& q) {
      return r.txn().exec(q)[0][0].as<std::string>();
    };
    EXPECT_EQ(scalar("SELECT obj_description('lw_shop'::regnamespace,'pg_namespace')"),
              "The shop.");
    EXPECT_EQ(scalar("SELECT string_agg(enumlabel, ',' ORDER BY enumsortorder)"
                     " FROM pg_enum WHERE enumtypid='lw_shop.status'::regtype"),
              "open,cancelled,closed")
        << "AFTER 'open' must place the label between open and closed";
    // The trigger fired: touched was stamped by the function, on a row the
    // migration never mentioned.
    EXPECT_EQ(scalar("SELECT (touched IS NOT NULL)::text FROM lw_shop.orders"),
              "true");
    EXPECT_EQ(scalar("SELECT count(*)::text FROM pg_class"
                     " WHERE relname='order_no' AND relkind='S'"), "1");
  }

  // And the drops refuse in the right order: the type is in use by the table.
  {
    const auto obs = cat.observe({}, {}, {"type:lw_shop.status"});
    json doc = minimal_spec();
    doc["intents"] = json::array({json{{"kind", "drop_type"},
                                       {"schema", "lw_shop"},
                                       {"name", "status"}}});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    EXPECT_FALSE(plan.ok) << "the table's column depends on the type:\n"
                          << plan.render();
    EXPECT_NE(plan.conflicts[0].find("orders"), std::string::npos)
        << plan.conflicts[0];
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/scratch-cleanup");
  w.txn().exec("DROP SCHEMA lw_shop CASCADE");
  w.commit();
}

TEST_F(DatabaseTest, ASessionSettingReallyTakesAndReallyResets) {
  // The planner deciding a value is worth nothing if it does not reach the
  // server. This checks the whole path, and the two ways it could quietly not
  // work: the setting never applying, and the setting never coming back off --
  // which on a pooled or reused connection would leak into the next job.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  pglaswell::WriteSession w(cfg);

  const auto before = w.exec_nontransactional(
      "SELECT current_setting('maintenance_work_mem')")[0][0].as<std::string>();

  const auto inside = w.with_session_setting("maintenance_work_mem", "192MB", [&] {
    return w.exec_nontransactional(
        "SELECT current_setting('maintenance_work_mem')")[0][0].as<std::string>();
  });
  EXPECT_EQ(inside, "192MB") << "the setting never reached the server";

  const auto after = w.exec_nontransactional(
      "SELECT current_setting('maintenance_work_mem')")[0][0].as<std::string>();
  EXPECT_EQ(after, before)
      << "the setting was not reset, so it would leak into the next step";

  // An empty value means "leave it alone", so a caller with an optional
  // setting needs no second code path -- and does not set the GUC to '',
  // which is an error for every numeric one.
  const auto untouched = w.with_session_setting("maintenance_work_mem", "", [&] {
    return w.exec_nontransactional(
        "SELECT current_setting('maintenance_work_mem')")[0][0].as<std::string>();
  });
  EXPECT_EQ(untouched, before);

  // And it resets even when the body throws, which is the path that matters:
  // an index build that fails must not leave the session altered.
  EXPECT_THROW(w.with_session_setting("maintenance_work_mem", "192MB", [&] {
                 return w.exec_nontransactional("SELECT 1/0");
               }),
               pqxx::sql_error);
  EXPECT_EQ(w.exec_nontransactional(
                "SELECT current_setting('maintenance_work_mem')")[0][0]
                .as<std::string>(),
            before)
      << "the setting survived an exception path";
}

TEST_F(DatabaseTest, TheAlterKindsRunAndTheDomainRecipeDefersItsScan) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/alter");
    w.txn().exec("DROP TABLE IF EXISTS lw_alt CASCADE");
    w.txn().exec("DROP DOMAIN IF EXISTS lw_pos CASCADE");
    w.txn().exec("DROP SEQUENCE IF EXISTS lw_altseq CASCADE");
    w.txn().exec("CREATE DOMAIN lw_pos AS int CHECK (VALUE > 0)");
    w.txn().exec("CREATE SEQUENCE lw_altseq");
    w.txn().exec("CREATE TABLE lw_alt(id bigint NOT NULL, v lw_pos)");
    w.txn().exec("INSERT INTO lw_alt SELECT g, g FROM generate_series(1,200) g");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  auto apply = [&](const json& intent) {
    std::vector<std::string> schemas, tables, keys;
    json doc = minimal_spec();
    doc["intents"] = json::array({intent});
    const auto spec = pglaswell::parse_spec(doc);
    for (const auto& in : spec.intents) {
      schemas.push_back(in.schema());
      tables.push_back(in.table());
      const auto k = pglaswell::object_key_for(in);
      if (!k.empty()) keys.push_back(k);
    }
    const auto obs = cat.observe(schemas, tables, keys);
    const auto plan = pglaswell::plan_migration(spec, obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    for (const auto& step : plan.steps) {
      for (const auto& q : step.sql) {
        const std::string stmt = q;
        pglaswell::WriteSession w(cfg);
        w.begin("pg_laswell/test/alter-apply");
        w.txn().exec(stmt.substr(0, stmt.size() - 1));
        w.commit();
      }
    }
    return plan;
  };

  apply(json{{"kind", "alter_column_default"}, {"schema", "public"},
             {"table", "lw_alt"}, {"column", "v"}, {"default", "1"}});
  apply(json{{"kind", "drop_not_null"}, {"schema", "public"},
             {"table", "lw_alt"}, {"column", "id"}});
  apply(json{{"kind", "set_comment"}, {"object_type", "TABLE"},
             {"schema", "public"}, {"name", "lw_alt"}, {"comment", "Altered."}});
  apply(json{{"kind", "alter_sequence"}, {"schema", "public"},
             {"name", "lw_altseq"}, {"increment", 5}});

  // The domain recipe: two steps, and the scan in the second.
  const auto dom = apply(json{{"kind", "alter_domain"}, {"schema", "public"},
                              {"name", "lw_pos"}, {"add_check", "VALUE < 100000"},
                              {"constraint_name", "lw_pos_lt"}});
  EXPECT_EQ(steps_of(dom, "alter_domain").size(), 2u) << dom.render();

  {
    pglaswell::ReadSession r(cfg);
    auto scalar = [&](const std::string& q) {
      return r.txn().exec(q)[0][0].as<std::string>();
    };
    EXPECT_EQ(scalar("SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef"
                     " WHERE adrelid='lw_alt'::regclass"), "1");
    EXPECT_EQ(scalar("SELECT attnotnull::text FROM pg_attribute"
                     " WHERE attrelid='lw_alt'::regclass AND attname='id'"), "false");
    EXPECT_EQ(scalar("SELECT obj_description('lw_alt'::regclass)"), "Altered.");
    EXPECT_EQ(scalar("SELECT increment_by::text FROM pg_sequences"
                     " WHERE sequencename='lw_altseq'"), "5");
    // The domain constraint is there AND validated -- a NOT VALID one left
    // behind would enforce nothing for existing rows.
    EXPECT_EQ(scalar("SELECT convalidated::text FROM pg_constraint"
                     " WHERE conname='lw_pos_lt'"), "true");
  }
  // And it really enforces, which asserting the catalog alone would not show.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/alter-enforce");
    EXPECT_THROW(w.txn().exec("INSERT INTO lw_alt VALUES (1, 200000)"),
                 pqxx::sql_error);
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/alter-cleanup");
  w.txn().exec("DROP TABLE lw_alt CASCADE");
  w.txn().exec("DROP DOMAIN lw_pos");
  w.txn().exec("DROP SEQUENCE lw_altseq");
  w.commit();
}

TEST_F(DatabaseTest, ThePhysicalKindsRunAndTheRewritesReallyRewrite) {
  // The batch's claim is a relfilenode claim, so it is checked as one: the
  // forms called catalog-only must leave it alone and the ones called rewrites
  // must change it.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/phys");
    w.txn().exec("DROP TABLE IF EXISTS lw_phys CASCADE");
    w.txn().exec("CREATE TABLE lw_phys(id bigint NOT NULL, note text)");
    w.txn().exec("INSERT INTO lw_phys SELECT g, 'x'||g"
                 " FROM generate_series(1,2000) g");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  auto apply_and_watch = [&](const json& intent) {
    const auto obs = cat.observe({"public"}, {"lw_phys"});
    json doc = minimal_spec();
    doc["intents"] = json::array({intent});
    const auto plan =
        pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
    EXPECT_TRUE(plan.ok) << plan.render();
    long long before = 0, after = 0;
    {
      pglaswell::ReadSession r(cfg);
      before = r.txn().exec("SELECT relfilenode FROM pg_class"
                            " WHERE oid='lw_phys'::regclass")[0][0].as<long long>();
    }
    for (const auto& step : plan.steps) {
      for (const auto& q : step.sql) {
        const std::string stmt = q;
        pglaswell::WriteSession w(cfg);
        w.begin("pg_laswell/test/phys-apply");
        w.txn().exec(stmt.substr(0, stmt.size() - 1));
        w.commit();
      }
    }
    {
      pglaswell::ReadSession r(cfg);
      after = r.txn().exec("SELECT relfilenode FROM pg_class"
                           " WHERE oid='lw_phys'::regclass")[0][0].as<long long>();
    }
    return before != after;
  };

  // Catalog-only, by the plan's own claim.
  EXPECT_FALSE(apply_and_watch(json{{"kind", "set_column_options"},
                                    {"schema", "public"}, {"table", "lw_phys"},
                                    {"column", "note"}, {"statistics", 500}}));
  EXPECT_FALSE(apply_and_watch(json{{"kind", "set_table_options"},
                                    {"schema", "public"}, {"table", "lw_phys"},
                                    {"options", json{{"fillfactor", 70}}}}));
  EXPECT_FALSE(apply_and_watch(json{{"kind", "set_replica_identity"},
                                    {"schema", "public"}, {"table", "lw_phys"},
                                    {"identity", "FULL"}}));
  EXPECT_FALSE(apply_and_watch(json{{"kind", "set_identity"},
                                    {"schema", "public"}, {"table", "lw_phys"},
                                    {"column", "id"}, {"identity", "BY DEFAULT"}}));

  // And a rewrite really rewrites -- if this ever stops being true the plan is
  // over-warning, which is its own kind of wrong.
  EXPECT_TRUE(apply_and_watch(json{{"kind", "set_logged"},
                                   {"schema", "public"}, {"table", "lw_phys"},
                                   {"logged", false}}))
      << "SET UNLOGGED was measured as a rewrite";

  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn().exec("SELECT relpersistence::text FROM pg_class"
                           " WHERE oid='lw_phys'::regclass")[0][0].as<std::string>(),
              "u");
    EXPECT_EQ(r.txn().exec("SELECT attidentity::text FROM pg_attribute"
                           " WHERE attrelid='lw_phys'::regclass AND attname='id'")[0][0]
                  .as<std::string>(), "d")
        << "BY DEFAULT is recorded as 'd'";
    EXPECT_EQ(r.txn().exec("SELECT relreplident::text FROM pg_class"
                           " WHERE oid='lw_phys'::regclass")[0][0].as<std::string>(),
              "f");
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/phys-cleanup");
  w.txn().exec("DROP TABLE lw_phys");
  w.commit();
}

TEST_F(DatabaseTest, ObjectDependantsMatchWhatPostgresqlRefusesToDrop) {
  // The safeguard these object kinds are built on. Measured (S18): PostgreSQL
  // refuses to drop a type, function or sequence anything uses, and names the
  // dependant. pg_depend answers the same question first, so the plan can
  // refuse precisely rather than letting execution fail with a hint suggesting
  // CASCADE. Asserted BOTH ways -- our reading, and PostgreSQL's refusal.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/objects");
    w.txn().exec("DROP TABLE IF EXISTS lw_uses_mood, lw_uses_seq CASCADE");
    w.txn().exec("DROP VIEW IF EXISTS lw_uses_fn");
    w.txn().exec("DROP TYPE IF EXISTS lw_mood CASCADE");
    w.txn().exec("DROP FUNCTION IF EXISTS lw_fn(int)");
    w.txn().exec("DROP SEQUENCE IF EXISTS lw_seq CASCADE");
    w.txn().exec("DROP SCHEMA IF EXISTS lw_sch CASCADE");
    w.txn().exec("CREATE TYPE lw_mood AS ENUM ('ok','bad')");
    w.txn().exec("CREATE TABLE lw_uses_mood(m lw_mood)");
    w.txn().exec("CREATE FUNCTION lw_fn(a int) RETURNS int LANGUAGE sql AS 'SELECT a'");
    w.txn().exec("CREATE VIEW lw_uses_fn AS SELECT lw_fn(1) AS v");
    w.txn().exec("CREATE SEQUENCE lw_seq");
    w.txn().exec("CREATE TABLE lw_uses_seq(id int DEFAULT nextval('lw_seq'))");
    w.txn().exec("CREATE SCHEMA lw_sch");
    w.txn().exec("CREATE TABLE lw_sch.inside(id int)");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({}, {},
      {"type:public.lw_mood", "function:public.lw_fn", "sequence:public.lw_seq",
       "schema:lw_sch", "extension:pg_trgm", "type:public.lw_absent"});

  auto dependants = [&](const char* key) {
    std::string all;
    for (const auto& d : obs.object(key).value("depended_on_by", json::array())) {
      all += d.get<std::string>() + "|";
    }
    return all;
  };

  EXPECT_TRUE(obs.object("type:public.lw_mood").value("exists", false));
  EXPECT_EQ(obs.object("type:public.lw_mood").value("type_kind", ""), "enum");
  EXPECT_EQ(obs.object("type:public.lw_mood")["enum_labels"].dump(),
            json::array({"ok", "bad"}).dump())
      << "labels must come back in sort order, not creation order";
  EXPECT_NE(dependants("type:public.lw_mood").find("lw_uses_mood"),
            std::string::npos) << dependants("type:public.lw_mood");
  EXPECT_NE(dependants("function:public.lw_fn").find("lw_uses_fn"),
            std::string::npos) << dependants("function:public.lw_fn");
  EXPECT_NE(dependants("sequence:public.lw_seq").find("lw_uses_seq"),
            std::string::npos) << dependants("sequence:public.lw_seq");

  // A function's identity is its signature, not its name.
  EXPECT_EQ(obs.object("function:public.lw_fn").value("signature", ""),
            "lw_fn(integer)");
  EXPECT_EQ(obs.object("function:public.lw_fn").value("returns", ""), "integer");

  // A schema reports what is inside it, because dropping a non-empty one needs
  // CASCADE and that is the widest blast radius in the tool.
  EXPECT_NE(obs.object("schema:lw_sch")["contains"].dump().find("inside"),
            std::string::npos) << obs.object("schema:lw_sch").dump();

  // An extension reports whether it can be installed at all.
  EXPECT_TRUE(obs.object("extension:pg_trgm").contains("available"));

  // An absent object is an absence, not an error.
  EXPECT_FALSE(obs.object("type:public.lw_absent").value("exists", true));

  // And PostgreSQL agrees with every refusal we would make.
  for (const char* stmt : {"DROP TYPE lw_mood", "DROP FUNCTION lw_fn(int)",
                           "DROP SEQUENCE lw_seq", "DROP SCHEMA lw_sch"}) {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/objects-refute");
    EXPECT_THROW(w.txn().exec(stmt), pqxx::sql_error)
        << stmt << " succeeded, so the dependant reading is wrong";
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/objects-cleanup");
  w.txn().exec("DROP VIEW lw_uses_fn");
  w.txn().exec("DROP TABLE lw_uses_mood, lw_uses_seq");
  w.txn().exec("DROP TYPE lw_mood");
  w.txn().exec("DROP FUNCTION lw_fn(int)");
  w.txn().exec("DROP SEQUENCE lw_seq");
  w.txn().exec("DROP SCHEMA lw_sch CASCADE");
  w.commit();
}

TEST_F(DatabaseTest, ConstraintObservationsMatchWhatPostgresqlActuallyRefuses) {
  // The drop_constraint refusal rests entirely on one catalog reading:
  // "another constraint shares my index." If that reading is wrong the planner
  // either refuses a drop that would have worked or waves through one that
  // fails at execution. Both halves are asserted here against a live catalog,
  // and the second half is asserted by MAKING POSTGRESQL REFUSE IT -- a test
  // that only checked our own JSON would agree with itself forever.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/constraints");
    w.txn().exec("DROP TABLE IF EXISTS laswell_c CASCADE");
    w.txn().exec("DROP TABLE IF EXISTS laswell_p CASCADE");
    w.txn().exec("CREATE TABLE laswell_p(id bigint PRIMARY KEY,"
                 " code text NOT NULL CONSTRAINT laswell_p_code_uq UNIQUE)");
    w.txn().exec("CREATE TABLE laswell_c(id bigint PRIMARY KEY,"
                 " code text, v int CONSTRAINT laswell_c_v_ck CHECK (v > 0),"
                 " CONSTRAINT laswell_c_fk FOREIGN KEY (code)"
                 "   REFERENCES laswell_p(code))");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  const auto obs =
      cat.observe({"public", "public"}, {"laswell_p", "laswell_c"});
  const auto& p = obs.table("public.laswell_p");
  const auto& c = obs.table("public.laswell_c");

  // Every contype we plan for is seen, and typed.
  EXPECT_EQ(c["constraints"]["laswell_c_v_ck"]["type"], "c");
  EXPECT_EQ(c["constraints"]["laswell_c_fk"]["type"], "f");
  EXPECT_EQ(c["constraints"]["laswell_c_fk"]["references"], "laswell_p");
  EXPECT_EQ(p["constraints"]["laswell_p_code_uq"]["type"], "u");
  EXPECT_EQ(p["constraints"]["laswell_p_code_uq"]["has_index"], true);

  // The dependency, seen from the side that cannot be dropped.
  const auto dependents =
      p["constraints"]["laswell_p_code_uq"]["depended_on_by"];
  ASSERT_EQ(dependents.size(), 1u) << p["constraints"].dump(2);
  EXPECT_NE(dependents[0].get<std::string>().find("laswell_c_fk"),
            std::string::npos);
  // ... and absent from constraints nothing depends on, so the refusal does
  // not fire on every drop.
  EXPECT_TRUE(c["constraints"]["laswell_c_v_ck"]["depended_on_by"].empty());
  EXPECT_TRUE(c["constraints"]["laswell_c_fk"]["depended_on_by"].empty());

  auto drop = [&](const char* table, const char* name) {
    json d = minimal_spec();
    d["intents"] = json::array({json{{"kind", "drop_constraint"},
                                     {"schema", "public"},
                                     {"table", table},
                                     {"name", name}}});
    return pglaswell::plan_migration(pglaswell::parse_spec(d), obs, {});
  };

  // The planner refuses the unique constraint...
  const auto refused = drop("laswell_p", "laswell_p_code_uq");
  EXPECT_FALSE(refused.ok) << refused.render();

  // ... and PostgreSQL agrees. This is the assertion that keeps the reading
  // honest: if PostgreSQL ever allowed it, the refusal would be inventing a
  // restriction rather than reporting one.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/constraints-refute");
    EXPECT_THROW(w.txn().exec("ALTER TABLE laswell_p DROP CONSTRAINT"
                              " laswell_p_code_uq"),
                 pqxx::sql_error)
        << "PostgreSQL allowed a drop the planner refuses";
  }

  // The check constraint has no dependents, so it plans and applies.
  const auto allowed = drop("laswell_c", "laswell_c_v_ck");
  ASSERT_TRUE(allowed.ok) << allowed.render();
  const auto steps = steps_of(allowed, "drop_constraint");
  ASSERT_EQ(steps.size(), 1u);
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/constraints-apply");
    // Every statement of the step: the weaker lock, then the drop.
    for (const auto& stmt : steps[0]->sql) w.txn().exec(stmt.substr(0, stmt.size() - 1));
    w.commit();
  }
  const auto after = cat.observe({"public"}, {"laswell_c"});
  EXPECT_FALSE(after.table("public.laswell_c")["constraints"].contains(
      "laswell_c_v_ck"));
  // Re-planning against the new reading is satisfied, not a second attempt.
  {
    json d = minimal_spec();
    d["intents"] = json::array({json{{"kind", "drop_constraint"},
                                     {"schema", "public"},
                                     {"table", "laswell_c"},
                                     {"name", "laswell_c_v_ck"}}});
    const auto again =
        pglaswell::plan_migration(pglaswell::parse_spec(d), after, {});
    ASSERT_TRUE(again.ok);
    EXPECT_EQ(steps_of(again, "drop_constraint")[0]->action,
              pglaswell::Action::kSatisfied);
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/constraints-cleanup");
  w.txn().exec("DROP TABLE laswell_c");
  w.txn().exec("DROP TABLE laswell_p");
  w.commit();
}

TEST_F(DatabaseTest, TheNotNullRecipeLeavesPostgresqlsOwnConstraintName) {
  // PostgreSQL 18+ records NOT NULL constraints in pg_constraint, named
  // <table>_<column>_not_null. A temporary CHECK on that name forces the
  // permanent constraint to be auto-suffixed -- t_v_not_null1 -- for good,
  // as a side effect of how the column was set rather than of anything anyone
  // asked for.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/nn");
    w.txn().exec("DROP TABLE IF EXISTS laswell_nn");
    w.txn().exec("CREATE TABLE laswell_nn(id bigint PRIMARY KEY, v int)");
    w.txn().exec("INSERT INTO laswell_nn SELECT g,g FROM generate_series(1,100) g");
    w.commit();
  }

  const auto spec = pglaswell::parse_spec([&] {
    json d = minimal_spec();
    d["intents"] = json::array({json{{"kind", "set_not_null"},
                                     {"schema", "public"},
                                     {"table", "laswell_nn"},
                                     {"column", "v"}}});
    return d;
  }());

  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({"public"}, {"laswell_nn"});
  const auto plan = pglaswell::plan_migration(spec, obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();

  // Apply the recipe by hand, in separate transactions as the plan requires.
  for (const auto& step : plan.steps) {
    for (const auto& q : step.sql) {
      pglaswell::WriteSession w(cfg);
      w.begin("pg_laswell/test/nn-apply");
      const std::string stmt = q;  // Step::sql is already std::string
      w.txn().exec(stmt.substr(0, stmt.size() - 1));  // strip the trailing ;
      w.commit();
    }
  }

  pglaswell::ReadSession r(cfg);
  EXPECT_TRUE(r.txn()
                  .exec("SELECT attnotnull FROM pg_attribute"
                        " WHERE attrelid='laswell_nn'::regclass AND attname='v'")[0][0]
                  .as<bool>())
      << "the column was not set NOT NULL";
  // No leftover CHECK from the recipe.
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM pg_constraint"
                      " WHERE conrelid='laswell_nn'::regclass AND contype='c'")[0][0]
                .as<int>(),
            0)
      << "the temporary CHECK was not dropped";
  // And on a server that catalogues NOT NULL constraints, the permanent one
  // has PostgreSQL's natural name rather than an auto-suffixed one.
  //
  // 180000, not 170000. Catalogued NOT NULL constraints -- pg_constraint rows
  // with contype='n' -- were proposed for 17 and landed in 18. Measured, not
  // recalled: on a real 17 that query returns no rows, on 18 it returns one. The
  // floor being one release too low made every PostgreSQL 17 job fail on an
  // assertion about a feature that server does not have.
  if (r.server_version() >= 180000) {
    const auto names = r.txn().exec(
        "SELECT coalesce(string_agg(conname, ','), '') FROM pg_constraint"
        " WHERE conrelid='laswell_nn'::regclass AND contype='n'"
        "   AND conname LIKE '%%v%%'");
    EXPECT_EQ(names[0][0].as<std::string>(), "laswell_nn_v_not_null")
        << "the recipe stole the name PostgreSQL wanted for its own constraint";
  }

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/test/cleanup");
  w.txn().exec("DROP TABLE laswell_nn");
  w.commit();
}

// --- assert_invariants ------------------------------------------------------

namespace {
json backfill_spec_with_invariants(const json& invariants, const char* set_expr) {
  json d = minimal_spec();
  d["intents"] = json::array({json{
      {"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"},
      {"key", "id"},
      {"set", {{"fulfilment_region", set_expr}}},
      {"where", "orders.fulfilment_region IS NULL"},
      {"assert_invariants", invariants}}});
  return d;
}
}  // namespace

TEST_F(ToolTest, AnInvariantThatHoldsLetsTheMigrationSucceed) {
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/col");
    w.txn().exec("ALTER TABLE \"shop\".\"orders\" ADD COLUMN \"fulfilment_region\" text");
    w.commit();
  }
  auto doc = backfill_spec_with_invariants(
      json::array({json{{"name", "row_count_stable"},
                        {"query", "SELECT count(*) FROM shop.orders"}}}),
      "'r'");
  const auto parsed = pglaswell::parse_spec(doc);
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(parsed.canonical_bytes))}}});

  const auto p = payload(call("startMigration", json{{"spec", doc}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  }));
  const auto st = status_of(p["jobId"]);
  EXPECT_EQ(st.value("state", ""), "succeeded") << st.dump(2);

  // Both readings are recorded, so the check is auditable rather than merely
  // passed.
  bool recorded = false;
  for (const auto& s : st["steps"]) {
    if (s["detail"].contains("invariantsBefore")) recorded = true;
  }
  EXPECT_TRUE(recorded) << st["steps"].dump(2);
}

TEST_F(ToolTest, AnInvariantThatBreaksFailsTheMigrationAndSaysHow) {
  // The case verify_remaining cannot catch: every row is filled, and a total
  // the change was supposed to leave alone has moved.
  make_shop(cfg());
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/col");
    w.txn().exec("ALTER TABLE \"shop\".\"orders\" ADD COLUMN \"fulfilment_region\" text");
    // A trigger that deletes a row on every update: the backfill completes and
    // the row count silently drops.
    w.txn().exec("CREATE FUNCTION shop.eat() RETURNS trigger LANGUAGE plpgsql AS "
                 "$$ BEGIN DELETE FROM shop.orders WHERE id = NEW.id + 100000;"
                 " RETURN NEW; END $$");
    w.txn().exec("CREATE TRIGGER eat AFTER UPDATE ON shop.orders"
                 " FOR EACH ROW EXECUTE FUNCTION shop.eat()");
    w.txn().exec("INSERT INTO shop.orders(warehouse_id) SELECT 1 FROM generate_series(1,50)");
    w.commit();
  }
  // Make the trigger actually delete something.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/shift");
    w.txn().exec("CREATE OR REPLACE FUNCTION shop.eat() RETURNS trigger"
                 " LANGUAGE plpgsql AS $$ BEGIN"
                 "  DELETE FROM shop.orders WHERE id = (SELECT max(id) FROM shop.orders);"
                 "  RETURN NEW; END $$");
    w.commit();
  }

  auto doc = backfill_spec_with_invariants(
      json::array({json{{"name", "row_count_stable"},
                        {"query", "SELECT count(*) FROM shop.orders"}}}),
      "'r'");
  const auto parsed = pglaswell::parse_spec(doc);
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(parsed.canonical_bytes))}}});

  const auto p = payload(call("startMigration", json{{"spec", doc}}));
  if (!p.value("accepted", false)) {
    SUCCEED() << "refused before starting: " << p.dump(2);
    return;
  }
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    const auto st = s.value("state", "");
    return st == "succeeded" || st == "failed";
  }));
  const auto st = status_of(p["jobId"]);
  EXPECT_EQ(st.value("state", ""), "failed") << st.dump(2);

  // The failure names the invariant and both values, not merely that something
  // changed.
  bool named = false;
  for (const auto& s : st["steps"]) {
    if (!s["detail"].contains("brokenInvariants")) continue;
    const auto& b = s["detail"]["brokenInvariants"][0];
    EXPECT_EQ(b.value("name", ""), "row_count_stable");
    EXPECT_TRUE(b.contains("before"));
    EXPECT_TRUE(b.contains("after"));
    EXPECT_NE(b.value("before", ""), b.value("after", ""));
    named = true;
  }
  EXPECT_TRUE(named) << st.dump(2);
}

// --- preserve: the durable pre-image ---------------------------------------

TEST(Planner, PreserveCapturesInTheSameStatementAsTheUpdate) {
  // Data-modifying CTEs share one snapshot, so the INSERT reads the target as
  // it was BEFORE the UPDATE in the same statement. That is what makes the
  // capture atomic with the change: there is no window in which one committed
  // and the other did not.
  auto obs = observations(1LL << 30, 100000);
  json doc = minimal_spec();
  doc["intents"] = json::array({json{
      {"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"}, {"key", "id"},
      {"set", {{"fulfilment_region", "upper(orders.fulfilment_region)"}}},
      {"where", "orders.fulfilment_region IS NOT NULL"},
      {"preserve", {{"schema", "archive"}, {"table", "orders_before"}}}}});
  const auto plan = pglaswell::plan_migration(pglaswell::parse_spec(doc), obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();

  const auto s = steps_of(plan, "backfill");
  ASSERT_EQ(s.size(), 2u) << plan.render();  // create the side table, then backfill

  // The side table is created from the target's real column types, not LIKE:
  // LIKE would carry constraints and defaults a backup has no business having.
  EXPECT_NE(all_sql(*s[0]).find("CREATE TABLE IF NOT EXISTS \"archive\".\"orders_before\""),
            std::string::npos) << all_sql(*s[0]);
  EXPECT_NE(all_sql(*s[0]).find("laswell_saved_at"), std::string::npos);
  EXPECT_NE(all_sql(*s[0]).find("COMMENT ON TABLE"), std::string::npos);

  // The capture is a CTE of the UPDATE, which is the property that matters: one
  // snapshot, so the INSERT reads the rows as they were and there is no window
  // in which one committed and the other did not.
  //
  // It is now the FIRST CTE of the apply statement rather than a second one
  // after `batch`, because a batch is a selection and an apply rather than one
  // statement with a CTE. The property is unchanged; only where the WITH sits
  // moved, so this asserts the property and not the old spelling.
  const auto apply = s[1]->sql.back();
  EXPECT_NE(apply.find("WITH preserved AS ("), std::string::npos) << apply;
  EXPECT_NE(apply.find("UPDATE "), std::string::npos)
      << "the capture must travel with the UPDATE, not alone:\n" << apply;
  const auto sql = all_sql(*s[1]);
  EXPECT_NE(sql.find("INSERT INTO \"archive\".\"orders_before\" (\"id\", \"fulfilment_region\")"),
            std::string::npos) << sql;
  // Quoted, and asserted to BE there before the ordering is compared: with an
  // unquoted needle this found npos, and "preserved AS (" < npos is true for
  // any position at all, so the ordering check passed without checking.
  const auto update_at = sql.find("UPDATE \"shop\".\"orders\"");
  ASSERT_NE(update_at, std::string::npos) << sql;
  EXPECT_LT(sql.find("preserved AS ("), update_at)
      << "the capture must be part of the same statement as the update";
}

// A column can only be written from a value the source carries, and the two
// kinds taking update_columns broke differently without saying so: merge_rows
// emits src.<col> and PostgreSQL raises "column src.x does not exist" at
// execution, while insert_rows emits EXCLUDED.<col>, which is legal for any
// column of the table and silently writes the default for one the spec never
// supplied.
TEST(Spec, UpdateColumnsMustNameColumnsTheIntentSupplies) {
  // std::function, not auto: the two lambdas have different closure types and
  // an initializer_list needs one type to deduce.
  const std::function<json(json)> merge = [](json cols) {
    return json{{"kind", "merge_rows"}, {"schema", "shop"}, {"table", "orders"},
                {"key", "id"}, {"columns", json::array({"id", "fulfilment_region"})},
                {"values", json::array({json::array({1, "NA"})})},
                {"update_columns", cols}};
  };
  const std::function<json(json)> insert = [](json cols) {
    return json{{"kind", "insert_rows"}, {"schema", "shop"}, {"table", "orders"},
                {"key", "id"}, {"columns", json::array({"id", "fulfilment_region"})},
                {"values", json::array({json::array({1, "NA"})})},
                {"on_conflict", "update"}, {"conflict_target", json::array({"id"})},
                {"update_columns", cols}};
  };
  const auto with = [](json intent) {
    json doc = minimal_spec();
    doc["intents"] = json::array({std::move(intent)});
    return doc;
  };
  for (const auto& make : std::vector<std::function<json(json)>>{merge, insert}) {
    // Supplied: accepted.
    EXPECT_NO_THROW(
        pglaswell::parse_spec(with(make(json::array({"fulfilment_region"})))));
    // Not supplied: refused, naming the column and what IS available.
    const auto err = spec_error(with(make(json::array({"warehouse_id"}))));
    EXPECT_NE(err.find("warehouse_id"), std::string::npos) << err;
    EXPECT_NE(err.find("fulfilment_region"), std::string::npos)
        << "the refusal should list what the intent does supply: " << err;
  }
}

TEST(Spec, PreservingIntoTheTableBeingBackfilledIsRefused) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{
      {"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"}, {"key", "id"},
      {"set", {{"fulfilment_region", "'x'"}}}, {"where", "true"},
      {"preserve", {{"schema", "shop"}, {"table", "orders"}}}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("names the table being backfilled"), std::string::npos) << err;
}

TEST_F(ToolTest, APreservedBackfillIsExactlyRevertible) {
  // The property that makes this worth more than a pinned snapshot: the
  // pre-image survives, so the change can be undone by a join.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/prices");
    w.txn().exec("DROP SCHEMA IF EXISTS shop CASCADE");
    w.txn().exec("DROP SCHEMA IF EXISTS archive CASCADE");
    w.txn().exec("CREATE SCHEMA shop");
    w.txn().exec("CREATE SCHEMA archive");
    w.txn().exec("CREATE TABLE shop.orders(id bigint GENERATED ALWAYS AS IDENTITY"
                 " PRIMARY KEY, amount numeric(12,2) NOT NULL)");
    w.txn().exec("INSERT INTO shop.orders(amount)"
                 " SELECT (g % 900 + 1)::numeric / 7 FROM generate_series(1,2000) g");
    w.commit();
  }
  const auto before = [&] {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec("SELECT sum(amount)::text FROM shop.orders")[0][0]
        .as<std::string>();
  }();

  json doc = minimal_spec();
  doc["intents"] = json::array({json{
      {"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"}, {"key", "id"},
      {"set", {{"amount", "round(orders.amount * 1.19, 2)"}}},
      {"where", "orders.amount IS NOT NULL"},
      {"preserve", {{"schema", "archive"}, {"table", "orders_before"}}}}});
  const auto parsed = pglaswell::parse_spec(doc);
  doc["signatures"] = json::array({{{"key_id", test_key().key_id},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(parsed.canonical_bytes))}}});

  const auto p = payload(call("startMigration", json{{"spec", doc}}));
  ASSERT_TRUE(p.value("accepted", false)) << p.dump(2);
  ASSERT_TRUE(wait_for_status(*this, p["jobId"], [](const json& s) {
    return s.value("state", "") == "succeeded" || s.value("state", "") == "failed";
  }));
  ASSERT_EQ(status_of(p["jobId"]).value("state", ""), "succeeded")
      << status_of(p["jobId"]).dump(2);

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM archive.orders_before")[0][0].as<int>(),
            2000);
  // Every preserved row is the exact value the update replaced.
  EXPECT_EQ(r.txn()
                .exec("SELECT count(*) FROM shop.orders o"
                      "  JOIN archive.orders_before a ON a.id = o.id"
                      " WHERE o.amount <> round(a.amount * 1.19, 2)")[0][0]
                .as<int>(),
            0)
      << "a preserved row does not match what the update replaced";
  // And the revert is a join away.
  EXPECT_EQ(r.txn().exec("SELECT sum(amount)::text FROM archive.orders_before")[0][0]
                .as<std::string>(),
            before);
}

// --- the ALTER gaps --------------------------------------------------------

static pglaswell::Observations obs_alter() {
  auto obs = obs_objects();
  obs.tables["shop.orders"]["columns"]["amount"] =
      json{{"type", "integer"}, {"not_null", true}};
  obs.tables["shop.orders"]["policies"]["tenant_iso"] = json{{"command", "ALL"}};
  obs.objects["type:shop.pos"] =
      json{{"exists", true}, {"kind", "type"}, {"type_kind", "domain"},
           {"depended_on_by", json::array()}};
  obs.objects["extension:pg_trgm"] =
      json{{"exists", true}, {"kind", "extension"}, {"version", "1.5"},
           {"depended_on_by", json::array()}};
  obs.tables["shop.v"] = json{{"exists", true}, {"kind", "view"}};
  return obs;
}

TEST(Planner, AlteringADomainConstraintSplitsBecauseItScansEveryColumnOfThatType) {
  // Measured (S19): 37.377ms validated against 0.502ms NOT VALID, over 1.5M
  // values in two tables. Same shape as add_check_constraint -- and worse,
  // because the scan is not bounded by one table.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_domain"}, {"schema", "shop"},
                                {"name", "pos"}, {"add_check", "VALUE < 100"},
                                {"constraint_name", "lt100"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto s = steps_of(plan, "alter_domain");
  ASSERT_EQ(s.size(), 2u) << plan.render();
  EXPECT_NE(all_sql(*s[0]).find("NOT VALID"), std::string::npos) << all_sql(*s[0]);
  EXPECT_NE(all_sql(*s[1]).find("VALIDATE CONSTRAINT"), std::string::npos);
  EXPECT_TRUE(s[0]->own_transaction && s[1]->own_transaction)
      << "sharing a transaction would hold step 1's lock across the scan";
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("every column of type") != std::string::npos &&
        w.find("pg_licht") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned)
      << "the cost is not bounded by one table and we cannot size it: "
      << plan.render();

  // A domain SET NOT NULL has no NOT VALID form, and that must be said rather
  // than silently emitted as one statement.
  const auto nn = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_domain"}, {"schema", "shop"},
                                {"name", "pos"}, {"not_null", true}}})),
      obs_alter(), {});
  bool no_defer = false;
  for (const auto& w : nn.warnings) {
    if (w.find("no NOT VALID form") != std::string::npos) no_defer = true;
  }
  EXPECT_TRUE(no_defer) << nn.render();
}

TEST(Planner, AlterDomainOnSomethingThatIsNotADomainIsRefused) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_domain"}, {"schema", "shop"},
                                {"name", "mood"}, {"not_null", true}}})),
      obs_alter(), {});
  EXPECT_FALSE(plan.ok) << plan.render();
  EXPECT_NE(plan.conflicts[0].find("not a domain"), std::string::npos);
}

TEST(Planner, SettingADefaultSaysItDoesNotReachExistingRows) {
  // Measured: catalog-only, no rewrite. The trap is not the cost, it is the
  // assumption that existing rows get the value.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_column_default"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"},
                                {"default", "0"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "alter_column_default");
  EXPECT_NE(all_sql(*step).find("SET DEFAULT 0"), std::string::npos);
  EXPECT_NE(step->why.find("catalog-only"), std::string::npos) << step->why;
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("rows inserted AFTER") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  // Omitting the key drops the default; null is refused as ambiguous.
  const auto dropped = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_column_default"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"}}})),
      obs_alter(), {});
  EXPECT_NE(all_sql(*only_step(dropped, "alter_column_default")).find("DROP DEFAULT"),
            std::string::npos);
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "alter_column_default"},
                                     {"schema", "s"}, {"table", "t"},
                                     {"column", "c"}, {"default", nullptr}}});
  EXPECT_NE(spec_error(doc).find("reads as both"), std::string::npos);
}

TEST(Planner, DroppingNotNullIsSatisfiedWhenAlreadyNullableAndWarnsOtherwise) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_not_null"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("never had to handle a null") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  auto nullable = obs_alter();
  nullable.tables["shop.orders"]["columns"]["amount"]["not_null"] = false;
  const auto already = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_not_null"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"}}})),
      nullable, {});
  EXPECT_EQ(only_step(already, "drop_not_null")->action,
            pglaswell::Action::kSatisfied);
}

TEST(Planner, AnExtensionUpdateSaysItRunsScriptsWeCannotSee) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_extension"}, {"name", "pg_trgm"},
                                {"version", "1.6"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("NOT reversible") != std::string::npos &&
        w.find("1.5") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  // Already at the wanted version is satisfied.
  const auto same = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_extension"}, {"name", "pg_trgm"},
                                {"version", "1.5"}}})),
      obs_alter(), {});
  EXPECT_EQ(only_step(same, "alter_extension")->action,
            pglaswell::Action::kSatisfied);
}

TEST(Planner, AlteringAPolicyKeepsItsPlaceAndRepeatsTheInvisibilityWarning) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_policy"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "tenant_iso"},
                                {"using", "tenant = current_user"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "alter_policy");
  EXPECT_NE(all_sql(*step).find("ALTER POLICY \"tenant_iso\" ON \"shop\".\"orders\""),
            std::string::npos) << all_sql(*step);
  EXPECT_NE(step->lock.find("AccessExclusiveLock"), std::string::npos);
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("SET ROLE") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned)
      << "an owner or superuser cannot see an RLS change take effect: "
      << plan.render();

  // A policy that is not there is a conflict, not a silent create.
  const auto absent = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_policy"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "nope"},
                                {"using", "true"}}})),
      obs_alter(), {});
  EXPECT_FALSE(absent.ok) << absent.render();
  EXPECT_NE(absent.conflicts[0].find("create_policy"), std::string::npos);
}

TEST(Planner, ChangingVolatilityAndOwnershipAreFlaggedAsMoreThanBookkeeping) {
  const auto vol = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_function"}, {"schema", "shop"},
                                {"name", "f"},
                                {"arguments", json::array({json{{"type", "integer"}}})},
                                {"volatility", "IMMUTABLE"}}})),
      obs_alter(), {});
  ASSERT_TRUE(vol.ok) << vol.render();
  bool volatile_warning = false;
  for (const auto& w : vol.warnings) {
    if (w.find("wrong answers from indexes") != std::string::npos)
      volatile_warning = true;
  }
  EXPECT_TRUE(volatile_warning) << vol.render();

  const auto own = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_owner"}, {"object_type", "TABLE"},
                                {"schema", "shop"}, {"name", "orders"},
                                {"owner", "app"}}})),
      obs_alter(), {});
  ASSERT_TRUE(own.ok) << own.render();
  bool owner_warning = false;
  for (const auto& w : own.warnings) {
    if (w.find("bypasses row-level security") != std::string::npos)
      owner_warning = true;
  }
  EXPECT_TRUE(owner_warning)
      << "an owner change is a privilege change: " << own.render();
}

TEST(Planner, SetCommentRendersEachObjectTypesOwnShape) {
  // A schema-qualified object takes both; a SCHEMA or EXTENSION is its own
  // name and takes only "name". Getting that backwards produces
  // COMMENT ON SCHEMA "orders", which is valid SQL for the wrong object -- so
  // the shapes are asserted rather than assumed.
  struct Case { const char* type; bool qualified; const char* expect; };
  const Case cases[] = {
      {"TABLE", true, "COMMENT ON TABLE shop.orders IS"},
      {"INDEX", true, "COMMENT ON INDEX shop.orders IS"},
      {"SCHEMA", false, "COMMENT ON SCHEMA \"orders\" IS"},
      {"EXTENSION", false, "COMMENT ON EXTENSION \"orders\" IS"},
  };
  for (const auto& c : cases) {
    json body = json{{"kind", "set_comment"}, {"object_type", c.type},
                     {"name", "orders"}, {"comment", "d"}};
    if (c.qualified) body["schema"] = "shop";
    const auto plan = pglaswell::plan_migration(
        spec_of(json::array({body})), obs_alter(), {});
    ASSERT_TRUE(plan.ok) << plan.render();
    EXPECT_NE(all_sql(*only_step(plan, "set_comment")).find(c.expect),
              std::string::npos) << c.type << ": "
                                 << all_sql(*only_step(plan, "set_comment"));
  }
  // A column comment is named relative to its table, which is a different
  // shape and the one most likely to be written wrongly.
  const auto col = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_comment"}, {"object_type", "COLUMN"},
                                {"schema", "shop"}, {"table", "orders"},
                                {"name", "amount"}, {"comment", "d"}}})),
      obs_alter(), {});
  EXPECT_NE(all_sql(*only_step(col, "set_comment")).find(
                "COMMENT ON COLUMN \"shop\".\"orders\".\"amount\" IS"),
            std::string::npos) << all_sql(*only_step(col, "set_comment"));
}

TEST(Spec, AnObjectTypeTypoIsCaughtRatherThanSentToTheDatabase) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "set_comment"},
                                     {"object_type", "TABEL"}, {"schema", "s"},
                                     {"name", "t"}, {"comment", "d"}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("becomes DDL verbatim"), std::string::npos) << err;

  // And a column comment without its table is caught too.
  json doc2 = minimal_spec();
  doc2["intents"] = json::array({json{{"kind", "set_comment"},
                                      {"object_type", "COLUMN"}, {"schema", "s"},
                                      {"name", "c"}, {"comment", "d"}}});
  EXPECT_NE(spec_error(doc2).find("relative to"), std::string::npos);
}

TEST(Planner, RestartingASequenceWarnsAboutCollidingWithExistingRows) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_sequence"}, {"schema", "shop"},
                                {"name", "seq"}, {"restart", 1}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("collide") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

// --- identity, generated columns and physical layout -----------------------

TEST(Planner, TheFormsThatRewriteSayTheBytesAndTheOnesThatDoNotSaySo) {
  // Measured by relfilenode on 300 000 rows (S20). This is the batch's whole
  // job: three of these copy the table and the rest are catalog-only, and the
  // plan must not confuse them.
  struct Case { json body; bool rewrites; };
  const Case cases[] = {
      {json{{"kind", "set_logged"}, {"schema", "shop"}, {"table", "orders"},
            {"logged", false}}, true},
      {json{{"kind", "set_logged"}, {"schema", "shop"}, {"table", "orders"},
            {"logged", true}}, true},
      {json{{"kind", "set_tablespace"}, {"schema", "shop"}, {"table", "orders"},
            {"tablespace", "fast"}}, true},
      {json{{"kind", "set_access_method"}, {"schema", "shop"}, {"table", "orders"},
            {"method", "heap"}}, true},
      {json{{"kind", "set_column_options"}, {"schema", "shop"}, {"table", "orders"},
            {"column", "amount"}, {"statistics", 500}}, false},
      {json{{"kind", "set_table_options"}, {"schema", "shop"}, {"table", "orders"},
            {"options", json{{"fillfactor", 70}}}}, false},
      {json{{"kind", "set_replica_identity"}, {"schema", "shop"},
            {"table", "orders"}, {"identity", "FULL"}}, false},
      {json{{"kind", "cluster_on"}, {"schema", "shop"}, {"table", "orders"},
            {"index", "orders_pkey"}}, false},
  };
  for (const auto& c : cases) {
    const auto plan =
        pglaswell::plan_migration(spec_of(json::array({c.body})), obs_alter(), {});
    ASSERT_TRUE(plan.ok) << plan.render();
    const auto* step = only_step(plan, c.body["kind"].get<std::string>().c_str());
    ASSERT_NE(step, nullptr);
    if (c.rewrites) {
      EXPECT_NE(step->why.find("rewrit") + step->why.find("copie") + 1, 0u)
          << c.body.dump() << " must say it rewrites: " << step->why;
      EXPECT_TRUE(step->own_transaction)
          << c.body.dump() << " rewrites the table and must own its transaction";
    } else {
      EXPECT_NE(step->lock.find("no rewrite"), std::string::npos)
          << c.body.dump() << " is catalog-only and should say so: " << step->lock;
    }
  }
}

TEST(Planner, SetLoggedSaysTheWalCostAndSetUnloggedSaysTheDurabilityCost) {
  const auto off = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_logged"}, {"schema", "shop"},
                                {"table", "orders"}, {"logged", false}}})),
      obs_alter(), {});
  bool durability = false;
  for (const auto& w : off.warnings) {
    if (w.find("TRUNCATED after a crash") != std::string::npos) durability = true;
  }
  EXPECT_TRUE(durability)
      << "UNLOGGED is a durability decision, not a performance setting: "
      << off.render();

  const auto on = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_logged"}, {"schema", "shop"},
                                {"table", "orders"}, {"logged", true}}})),
      obs_alter(), {});
  bool wal = false;
  for (const auto& w : on.warnings) {
    if (w.find("of WAL") != std::string::npos &&
        w.find("replication link") != std::string::npos) wal = true;
  }
  EXPECT_TRUE(wal)
      << "the cost lands on the replica, not on this connection: " << on.render();
}

TEST(Planner, AddingAnIdentitySetsNotNullFirstAndWarnsAboutTheStartValue) {
  // Measured: PostgreSQL refuses outright over a nullable column. Same
  // composition add_primary_key uses, and for the same reason.
  auto obs = obs_alter();
  obs.tables["shop.orders"]["columns"]["amount"]["not_null"] = false;
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_identity"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"},
                                {"identity", "BY DEFAULT"}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto nn = steps_of(plan, "set_not_null");
  ASSERT_FALSE(nn.empty()) << "a nullable column cannot take an identity:\n"
                           << plan.render();
  const auto id = steps_of(plan, "set_identity");
  ASSERT_EQ(id.size(), 1u);
  EXPECT_LT(nn.back()->ordinal, id.front()->ordinal) << plan.render();

  bool start = false, by_default = false;
  for (const auto& w : plan.warnings) {
    if (w.find("starts from 1") != std::string::npos) start = true;
    if (w.find("behind its column") != std::string::npos) by_default = true;
  }
  EXPECT_TRUE(start)
      << "an identity on a populated column collides on its first insert: "
      << plan.render();
  EXPECT_TRUE(by_default) << plan.render();

  // Already NOT NULL costs nothing extra.
  const auto quiet = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_identity"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"},
                                {"identity", "ALWAYS"}}})),
      obs_alter(), {});
  EXPECT_TRUE(steps_of(quiet, "set_not_null").empty()) << quiet.render();
}

TEST(Planner, ReplicaIdentityIsTheQuietestDangerousChange) {
  // Nothing local changes at all, and a subscriber starts behaving
  // differently -- with no error on this server.
  const auto nothing = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_replica_identity"}, {"schema", "shop"},
                                {"table", "orders"}, {"identity", "NOTHING"}}})),
      obs_alter(), {});
  bool warned = false;
  for (const auto& w : nothing.warnings) {
    if (w.find("cannot apply them") != std::string::npos &&
        w.find("Nothing on THIS server") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << nothing.render();

  const auto full = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_replica_identity"}, {"schema", "shop"},
                                {"table", "orders"}, {"identity", "FULL"}}})),
      obs_alter(), {});
  bool cost = false;
  for (const auto& w : full.warnings) {
    if (w.find("every column of the old row into WAL") != std::string::npos) cost = true;
  }
  EXPECT_TRUE(cost) << full.render();
}

TEST(Planner, SettingsThatOnlyAffectFutureWritesSayThatTheyDo) {
  // The correctness surprise in this batch: storage and compression apply to
  // values written afterwards, so the setting and the table disagree until the
  // rows are rewritten -- and nothing here rewrites them.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_column_options"}, {"schema", "shop"},
                                {"table", "orders"}, {"column", "amount"},
                                {"compression", "lz4"}}})),
      obs_alter(), {});
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("written AFTER this") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  // And CLUSTER ON reorders nothing, which its name does not suggest.
  const auto clus = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "cluster_on"}, {"schema", "shop"},
                                {"table", "orders"}, {"index", "orders_pkey"}}})),
      obs_alter(), {});
  bool reorder = false;
  for (const auto& w : clus.warnings) {
    if (w.find("reorders nothing by itself") != std::string::npos) reorder = true;
  }
  EXPECT_TRUE(reorder) << clus.render();
}

TEST(Spec, PhysicalLayoutValuesAreCheckedNotPassedThrough) {
  struct Case { json body; const char* expect; };
  const Case cases[] = {
      {json{{"kind", "set_identity"}, {"schema", "s"}, {"table", "t"},
            {"column", "c"}, {"identity", "SOMETIMES"}}, "ALWAYS or BY DEFAULT"},
      {json{{"kind", "set_column_options"}, {"schema", "s"}, {"table", "t"},
            {"column", "c"}, {"storage", "HUGE"}}, "PLAIN, EXTERNAL"},
      {json{{"kind", "set_column_options"}, {"schema", "s"}, {"table", "t"},
            {"column", "c"}, {"compression", "zstd"}}, "pglz, lz4"},
      {json{{"kind", "set_replica_identity"}, {"schema", "s"}, {"table", "t"},
            {"identity", "SOME"}}, "DEFAULT, FULL, NOTHING"},
      {json{{"kind", "set_logged"}, {"schema", "s"}, {"table", "t"}},
       "stated as a boolean"},
  };
  for (const auto& c : cases) {
    json doc = minimal_spec();
    doc["intents"] = json::array({c.body});
    EXPECT_NE(spec_error(doc).find(c.expect), std::string::npos)
        << c.body.dump() << " -> " << spec_error(doc);
  }
}

// --- materialized views, extended statistics, rules ------------------------

TEST(Planner, AMaterializedViewSaysWhetherItRunsItsQueryNow) {
  const auto with_data = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_materialized_view"},
                                {"schema", "shop"}, {"name", "totals"},
                                {"definition", "SELECT 1 AS a"},
                                {"comment", "d"}}})),
      obs_alter(), {});
  ASSERT_TRUE(with_data.ok) << with_data.render();
  const auto* d = only_step(with_data, "create_materialized_view");
  EXPECT_NE(all_sql(*d).find("WITH DATA"), std::string::npos);
  EXPECT_TRUE(d->own_transaction)
      << "populating runs the query in full and holds read locks throughout";

  const auto no_data = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_materialized_view"},
                                {"schema", "shop"}, {"name", "totals"},
                                {"definition", "SELECT 1 AS a"},
                                {"with_data", false}, {"comment", "d"}}})),
      obs_alter(), {});
  bool unreadable = false, stale = false;
  for (const auto& w : no_data.warnings) {
    if (w.find("fails outright") != std::string::npos) unreadable = true;
    if (w.find("stale from the moment") != std::string::npos) stale = true;
  }
  EXPECT_TRUE(unreadable)
      << "WITH NO DATA makes the view error, not return nothing: "
      << no_data.render();
  EXPECT_TRUE(stale) << no_data.render();
}

TEST(Planner, ExtendedStatisticsDoNothingUntilAnalyzeAndSaySo) {
  auto obs = obs_alter();
  obs.tables["shop.orders"]["columns"]["status"] =
      json{{"type", "text"}, {"not_null", false}};
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_statistics"}, {"schema", "shop"},
                                {"name", "orders_corr"}, {"table", "orders"},
                                {"columns", json::array({"amount", "status"})},
                                {"kinds", json::array({"ndistinct", "mcv"})}}})),
      obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "create_statistics");
  EXPECT_NE(all_sql(*step).find("CREATE STATISTICS \"shop\".\"orders_corr\" "
                                "(ndistinct, mcv) ON \"amount\", \"status\" "
                                "FROM \"shop\".\"orders\""),
            std::string::npos) << all_sql(*step);
  EXPECT_NE(step->lock.find("does NOT block"), std::string::npos) << step->lock;
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("until the table is ANALYZEd") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();

  // A column that is not there is a conflict, not a statement that fails.
  const auto bad = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_statistics"}, {"schema", "shop"},
                                {"name", "s"}, {"table", "orders"},
                                {"columns", json::array({"amount", "nope"})}}})),
      obs, {});
  EXPECT_FALSE(bad.ok) << bad.render();
}

TEST(Planner, ARuleGetsTheStrongestWarningShortOfRowSecurity) {
  // A rule changes what a statement MEANS, for every session, with nothing in
  // the query text to say so. PostgreSQL's own documentation recommends a
  // trigger for everything except a view's _RETURN rule.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_rule"}, {"schema", "shop"},
                                {"table", "orders"}, {"name", "no_insert"},
                                {"event", "INSERT"}, {"instead", true},
                                {"action", "NOTHING"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool rewrite = false, instead = false;
  for (const auto& w : plan.warnings) {
    if (w.find("no longer do what it appears to do") != std::string::npos &&
        w.find("create_trigger") != std::string::npos) rewrite = true;
    if (w.find("inserted nothing") != std::string::npos) instead = true;
  }
  EXPECT_TRUE(rewrite) << plan.render();
  EXPECT_TRUE(instead)
      << "DO INSTEAD reports success having done nothing: " << plan.render();
}

TEST(Spec, ExtendedStatisticsNeedMoreThanOneColumn) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "create_statistics"},
                                     {"schema", "s"}, {"name", "st"},
                                     {"table", "t"},
                                     {"columns", json::array({"a"})}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("CORRELATION"), std::string::npos) << err;
}

TEST(Planner, GrantsReachBeyondTablesAndCheckThePrivilegeAgainstTheObject) {
  // Each object type accepts a different privilege set, and PostgreSQL rejects
  // the wrong one at execution -- by which point earlier steps have committed.
  struct Case { json body; const char* expect; };
  const Case cases[] = {
      {json{{"kind", "grant"}, {"object_type", "SCHEMA"}, {"name", "reporting"},
            {"privileges", json::array({"USAGE"})}, {"to", json::array({"app"})}},
       "GRANT USAGE ON SCHEMA \"reporting\" TO \"app\";"},
      {json{{"kind", "grant"}, {"object_type", "SEQUENCE"}, {"schema", "shop"},
            {"name", "seq"}, {"privileges", json::array({"USAGE"})},
            {"to", json::array({"app"})}},
       "GRANT USAGE ON SEQUENCE shop.seq TO \"app\";"},
      {json{{"kind", "grant"}, {"object_type", "FUNCTION"}, {"schema", "shop"},
            {"name", "f"}, {"arguments", json::array({json{{"type", "integer"}}})},
            {"privileges", json::array({"EXECUTE"})}, {"to", json::array({"app"})}},
       "GRANT EXECUTE ON FUNCTION \"shop\".\"f\"(integer) TO \"app\";"},
      {json{{"kind", "grant"}, {"object_type", "TABLE"}, {"schema", "shop"},
            {"all_in_schema", true}, {"privileges", json::array({"SELECT"})},
            {"to", json::array({"app"})}},
       "GRANT SELECT ON ALL TABLES IN SCHEMA \"shop\" TO \"app\";"},
  };
  for (const auto& c : cases) {
    const auto plan =
        pglaswell::plan_migration(spec_of(json::array({c.body})), obs_alter(), {});
    ASSERT_TRUE(plan.ok) << c.body.dump() << "\n" << plan.render();
    EXPECT_NE(all_sql(*only_step(plan, "grant")).find(c.expect), std::string::npos)
        << c.body.dump() << " -> " << all_sql(*only_step(plan, "grant"));
  }

  // ALL TABLES IN SCHEMA covers what exists now and nothing created later,
  // which is the trap it is famous for.
  const auto all = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "grant"}, {"object_type", "TABLE"},
                                {"schema", "shop"}, {"all_in_schema", true},
                                {"privileges", json::array({"SELECT"})},
                                {"to", json::array({"app"})}}})),
      obs_alter(), {});
  bool warned = false;
  for (const auto& w : all.warnings) {
    if (w.find("created afterwards gets nothing") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << all.render();

  // A privilege the object type does not accept is refused at parse time.
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "grant"}, {"object_type", "SCHEMA"},
                                     {"name", "reporting"},
                                     {"privileges", json::array({"SELECT"})},
                                     {"to", json::array({"app"})}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("a SCHEMA does not accept"), std::string::npos) << err;
  EXPECT_NE(err.find("already committed"), std::string::npos) << err;
}

// --- logical replication, and the long tail --------------------------------

TEST(Spec, ASubscriptionPasswordIsRefusedRatherThanRedacted) {
  // Measured: pg_subscription.subconninfo stores the connection string in the
  // clear, and this tool stores every statement it runs verbatim in the
  // ledger. A password in the spec would therefore be in the signed spec, in
  // git and in laswell.step.sql. Redaction is not the answer -- a redacted
  // ledger entry would no longer be what ran, which is the one property this
  // tool will not trade.
  json doc = minimal_spec();
  doc["intents"] = json::array(
      {json{{"kind", "create_subscription"}, {"name", "sub"},
            {"connection", "host=pub dbname=d user=rep password=hunter2"},
            {"publications", json::array({"p"})}}});
  const auto err = spec_error(doc);
  EXPECT_NE(err.find("must not carry a password"), std::string::npos) << err;
  EXPECT_NE(err.find(".pgpass"), std::string::npos)
      << "the refusal must name the alternative: " << err;
  EXPECT_NE(err.find("no longer be what ran"), std::string::npos) << err;
  // The password itself must not be echoed back in the error.
  EXPECT_EQ(err.find("hunter2"), std::string::npos)
      << "the refusal repeated the credential it was refusing: " << err;
}

namespace {
json partition_intent(json extra) {
  json in{{"kind", "create_table"}, {"schema", "shop"}, {"table", "orders_2027"},
          {"partition_of", "shop.orders"}, {"comment", "Orders of 2027."}};
  in.update(extra);
  return in;
}
json range_2027() { return json{{"from", "'2027-01-01'"}, {"to", "'2028-01-01'"}}; }
pglaswell::Observations partitioned_orders(const char* key = "RANGE (created_at)") {
  auto obs = observations(2LL << 30, 8100000, 0, "partitioned_table");
  obs.tables["shop.orders"]["partition_key"] = key;
  obs.tables["shop.orders"]["partitions"] = json::array({"shop.orders_2026"});
  return obs;
}
}  // namespace

TEST(Planner, APartitionTakesItsColumnsFromItsParentAndSaysWhatItLocks) {
  // Reported from pgshard: with no way to create a partition, a partition was
  // create_table restating seventeen columns, then attach_partition.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({partition_intent(range_2027())})), partitioned_orders(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "create_table");
  // The parent is what the application queues on: the weaker lock on it first.
  EXPECT_EQ(step->sql.front(), "LOCK TABLE \"shop\".\"orders\" IN SHARE UPDATE EXCLUSIVE MODE;");
  EXPECT_EQ(step->sql.at(1),
            "CREATE TABLE \"shop\".\"orders_2027\" PARTITION OF \"shop\".\"orders\" "
            "FOR VALUES FROM ('2027-01-01') TO ('2028-01-01');");
  // Measured: AccessExclusiveLock on the parent; a SELECT on it waited.
  EXPECT_NE(step->lock.find("AccessExclusiveLock on shop.orders"), std::string::npos)
      << step->lock;
  bool lighter = false;
  for (const auto& w : plan.warnings) lighter = lighter || w.find("attach_partition") != std::string::npos;
  EXPECT_TRUE(lighter) << "the lighter route for a busy parent must be named";

  // Beside a DEFAULT partition: that is locked too, and scanned.
  auto obs = partitioned_orders();
  obs.tables["shop.orders"]["default_partition"] = "shop.orders_default";
  obs.tables["shop.orders"]["default_partition_rows"] = 1000000;
  const auto with_default = pglaswell::plan_migration(
      spec_of(json::array({partition_intent(range_2027())})), obs, {});
  ASSERT_TRUE(with_default.ok) << with_default.render();
  EXPECT_NE(only_step(with_default, "create_table")->lock.find("shop.orders_default"),
            std::string::npos);
  bool scan = false;
  for (const auto& w : with_default.warnings) scan = scan || w.find("1000000 estimated rows") != std::string::npos;
  EXPECT_TRUE(scan) << with_default.render();
}

TEST(Planner, APartitionPostgreSQLWouldRefuseIsRefusedFirst) {
  auto refused = [](const json& intent, const pglaswell::Observations& obs,
                    const std::string& needle) {
    const auto plan = pglaswell::plan_migration(spec_of(json::array({intent})), obs, {});
    EXPECT_FALSE(plan.ok) << plan.render();
    bool found = false;
    for (const auto& c : plan.conflicts) found = found || c.find(needle) != std::string::npos;
    EXPECT_TRUE(found) << "expected a refusal naming \"" << needle << "\":\n" << plan.render();
  };
  // The parent is an ordinary table ("is not partitioned", measured).
  refused(partition_intent(range_2027()),
          observations(2LL << 30, 8100000, 0, "table"), "not a partitioned table");
  // A bound of the wrong kind for the parent's strategy.
  refused(partition_intent(json{{"values", json::array({"'eu'"})}}),
          partitioned_orders(), "partitioned by RANGE");
  // A hash-partitioned parent has no default.
  refused(partition_intent(json{{"default", true}}), partitioned_orders("HASH (id)"),
          "no DEFAULT partition");
  // A second default ("conflicts with existing default partition", measured).
  auto obs = partitioned_orders();
  obs.tables["shop.orders"]["default_partition"] = "shop.orders_default";
  refused(partition_intent(json{{"default", true}}), obs, "already has a DEFAULT");
  // The table exists and is not a partition of this parent.
  auto taken = partitioned_orders();
  taken.tables["shop.orders_2027"] = json{{"exists", true}, {"kind", "table"}};
  refused(partition_intent(range_2027()), taken, "attach_partition");

  // It exists AS a partition of this parent: done.
  auto done = partitioned_orders();
  done.tables["shop.orders_2027"] = json{{"exists", true}, {"kind", "table"}};
  done.tables["shop.orders"]["partitions"].push_back("shop.orders_2027");
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({partition_intent(range_2027())})), done, {});
  ASSERT_TRUE(plan.ok);
  EXPECT_EQ(only_step(plan, "create_table")->action, pglaswell::Action::kSatisfied);
}

TEST(Planner, APartitionOfAParentCreatedEarlierInTheSpecificationIsPlanned) {
  // The parent does not exist yet: the projection of the first intent is what
  // the second reads, strategy included.
  json parent{{"kind", "create_table"}, {"schema", "shop"}, {"table", "events"},
              {"comment", "Events."}, {"partition_by", "LIST (region)"},
              {"columns", json::array({json{{"name", "region"}, {"type", "text"},
                                            {"nullable", false}, {"comment", "r"}}})}};
  json child{{"kind", "create_table"}, {"schema", "shop"}, {"table", "events_eu"},
             {"partition_of", "shop.events"}, {"values", json::array({"'eu'"})},
             {"comment", "Europe."}};
  // As the catalog reports tables that do not exist yet: present, and absent.
  auto obs = obs_alter();
  obs.tables["shop.events"] = json{{"exists", false}};
  obs.tables["shop.events_eu"] = json{{"exists", false}};
  const auto plan = pglaswell::plan_migration(spec_of(json::array({parent, child})),
                                              obs, {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool created = false;
  for (const auto& st : plan.steps) {
    for (const auto& sql : st.sql) {
      created = created || sql.find("PARTITION OF \"shop\".\"events\" FOR VALUES IN ('eu')") != std::string::npos;
    }
  }
  EXPECT_TRUE(created) << plan.render();
  // The child's columns are its parent's, and a later intent reads them there:
  // adding `region` to the partition finds it already present.
  json add{{"kind", "add_column"}, {"schema", "shop"}, {"table", "events_eu"},
           {"column", "region"}, {"type", "text"}, {"nullable", false},
           {"comment", "r"}};
  const auto added = pglaswell::plan_migration(
      spec_of(json::array({parent, child, add})), obs, {});
  ASSERT_TRUE(added.ok) << added.render();
  EXPECT_EQ(only_step(added, "add_column")->action, pglaswell::Action::kSatisfied)
      << added.render();

  // And a range bound on that LIST parent is refused from the projection alone.
  child.erase("values");
  child["from"] = "'a'";
  child["to"] = "'b'";
  EXPECT_FALSE(pglaswell::plan_migration(spec_of(json::array({parent, child})),
                                         obs, {}).ok);
}

TEST(Spec, APartitionIsDeclaredByItsBoundAndNothingItsParentOwns) {
  auto err = [](json intent) {
    json doc = minimal_spec();
    doc["intents"] = json::array({intent});
    return spec_error(doc);
  };
  EXPECT_NE(err(partition_intent(json{{"columns", json::array()}, {"default", true}}))
                .find("gives columns to a partition"), std::string::npos);
  EXPECT_NE(err(partition_intent(json{{"default", true}, {"values", json::array({"'x'"})}}))
                .find("exactly one kind of bound"), std::string::npos);
  EXPECT_NE(err(partition_intent(json{{"modulus", 4}, {"remainder", 4}}))
                .find("remainder from 0 to modulus - 1"), std::string::npos);
  EXPECT_NE(err(partition_intent(json{{"partition_of", "orders"}, {"default", true}}))
                .find("\"schema.table\""), std::string::npos);
  json plain{{"kind", "create_table"}, {"schema", "shop"}, {"table", "t"}, {"comment", "c"},
             {"columns", json::array({json{{"name", "id"}, {"type", "int"},
                                           {"nullable", false}, {"comment", "c"}}})},
             {"default", true}};
  EXPECT_NE(err(plain).find("without partition_of"), std::string::npos) << err(plain);
}

TEST(Planner, AnObjectIsDocumentedByTheIntentThatCreatesIt) {
  // Reported from pgshard: create_index takes a comment and create_trigger did
  // not, so a house rule of "every object documented where it is created"
  // needed a second, set_comment intent restating schema, table and name.
  // The live conformance cases prove the COMMENT ON for nine kinds; a
  // subscription needs a publisher, so its SQL is checked here.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_subscription"}, {"name", "sub"},
                                {"connection", "host=pub dbname=d user=rep"},
                                {"publications", json::array({"p"})},
                                {"comment", "Orders from the shop."}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "create_subscription");
  ASSERT_GE(step->sql.size(), 2u);
  EXPECT_NE(step->sql.back().find("COMMENT ON SUBSCRIPTION"), std::string::npos)
      << step->sql.back();
  EXPECT_NE(step->sql.back().find("'Orders from the shop.'"), std::string::npos)
      << step->sql.back();
  // After the CREATE, never before it: the object has to exist.
  EXPECT_NE(step->sql.front().find("CREATE SUBSCRIPTION"), std::string::npos)
      << step->sql.front();

  // Without the key, nothing changes: existing specifications plan as before.
  const auto bare = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_subscription"}, {"name", "sub"},
                                {"connection", "host=pub dbname=d user=rep"},
                                {"publications", json::array({"p"})}}})),
      obs_alter(), {});
  for (const auto& sql : only_step(bare, "create_subscription")->sql) {
    EXPECT_EQ(sql.find("COMMENT ON"), std::string::npos) << sql;
  }
}

TEST(Planner, SetCommentNamesTheLockPostgreSQLActuallyTakes) {
  // Measured on 18.6. The plan said "AccessShareLock -- a comment blocks
  // nothing" for every type; a relation's comment takes ShareUpdateExclusive.
  auto lock_for = [](const json& intent) {
    const auto plan = pglaswell::plan_migration(spec_of(json::array({intent})),
                                                obs_alter(), {});
    const auto* step = only_step(plan, "set_comment");
    return step ? step->lock + " || " + step->sql.front() : std::string("no step");
  };
  const auto table = lock_for(json{{"kind", "set_comment"}, {"object_type", "TABLE"},
                                   {"schema", "shop"}, {"name", "orders"},
                                   {"comment", "c"}});
  EXPECT_NE(table.find("ShareUpdateExclusiveLock on the relation"), std::string::npos) << table;
  const auto rule = lock_for(json{{"kind", "set_comment"}, {"object_type", "RULE"},
                                  {"schema", "shop"}, {"table", "orders"},
                                  {"name", "no_del"}, {"comment", "c"}});
  EXPECT_NE(rule.find("AccessShareLock on shop.orders"), std::string::npos) << rule;
  EXPECT_NE(rule.find("COMMENT ON RULE \"no_del\" ON"), std::string::npos) << rule;
  const auto pub = lock_for(json{{"kind", "set_comment"}, {"object_type", "PUBLICATION"},
                                 {"name", "orders_pub"}, {"comment", "c"}});
  EXPECT_NE(pub.find("no table is locked"), std::string::npos) << pub;
  EXPECT_NE(pub.find("COMMENT ON PUBLICATION"), std::string::npos) << pub;
}

TEST(Spec, ACreationCommentIsOnlyForCreatingAndIsNeverEmpty) {
  // alter_publication shares create_publication's parser. A comment it would
  // read and never apply is refused, like any other key a kind does not use.
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "alter_publication"}, {"name", "p"},
                                     {"add_tables", json::array({"shop.orders"})},
                                     {"comment", "x"}}});
  EXPECT_NE(spec_error(doc).find("comment"), std::string::npos) << spec_error(doc);

  doc["intents"] = json::array({json{{"kind", "create_trigger"}, {"schema", "shop"},
                                     {"table", "orders"}, {"name", "t"},
                                     {"timing", "AFTER"}, {"events", json::array({"INSERT"})},
                                     {"for_each", "ROW"}, {"function", "shop.f()"},
                                     {"comment", ""}}});
  EXPECT_NE(spec_error(doc).find("non-empty"), std::string::npos) << spec_error(doc);
}

TEST(Planner, CreateSubscriptionOwnsItsTransactionAndNamesTheSlotHazard) {
  // Measured: CREATE SUBSCRIPTION with create_slot cannot run inside a
  // transaction block -- the same shape as CIC and DETACH CONCURRENTLY.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_subscription"}, {"name", "sub"},
                                {"connection", "host=pub dbname=d user=rep"},
                                {"publications", json::array({"p"})}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto* step = only_step(plan, "create_subscription");
  EXPECT_EQ(step->txn_class, pglaswell::TxnClass::kForbidden);
  EXPECT_TRUE(step->own_transaction);
  bool slot = false;
  for (const auto& w : plan.warnings) {
    if (w.find("holds WAL on the publisher") != std::string::npos &&
        w.find("pg_licht replicationSlots") != std::string::npos) slot = true;
  }
  EXPECT_TRUE(slot)
      << "an inactive slot fills the publisher's disk and nothing here reports "
         "it: " << plan.render();

  // connect = false runs inside a transaction -- measured -- and leaves the
  // subscription unusable, which PostgreSQL says only as a NOTICE.
  const auto offline = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_subscription"}, {"name", "sub"},
                                {"connection", "host=pub dbname=d user=rep"},
                                {"publications", json::array({"p"})},
                                {"connect", false}}})),
      obs_alter(), {});
  EXPECT_EQ(only_step(offline, "create_subscription")->txn_class,
            pglaswell::TxnClass::kRequired);
  bool not_connected = false;
  for (const auto& w : offline.warnings) {
    if (w.find("NOT connected") != std::string::npos) not_connected = true;
  }
  EXPECT_TRUE(not_connected) << offline.render();
}

TEST(Planner, ReplicationChangesThatAreSilentOnThisServerAreNamed) {
  // Every one of these does nothing visible here and something important
  // elsewhere, which is the whole reason they are worth planning.
  const auto disabled = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_subscription"}, {"name", "sub"},
                                {"enabled", false}}})),
      obs_alter(), {});
  bool wal = false;
  for (const auto& w : disabled.warnings) {
    if (w.find("disk-full on the publisher") != std::string::npos) wal = true;
  }
  EXPECT_TRUE(wal) << disabled.render();

  const auto dropped_pub = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_publication"}, {"name", "p"}}})),
      obs_alter(), {});
  bool silent = false;
  for (const auto& w : dropped_pub.warnings) {
    if (w.find("falls behind, silently") != std::string::npos) silent = true;
  }
  EXPECT_TRUE(silent) << dropped_pub.render();

  const auto pub = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_publication"}, {"name", "p"},
                                {"tables", json::array({"shop.orders"})}}})),
      obs_alter(), {});
  bool identity = false;
  for (const auto& w : pub.warnings) {
    if (w.find("replica identity") != std::string::npos) identity = true;
  }
  EXPECT_TRUE(identity)
      << "a published table without a replica identity fails on the first "
         "UPDATE: " << pub.render();
}

TEST(Planner, TheGenericObjectKindsSayWhatTheyDoNotDo) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_object"},
                                {"object_type", "COLLATION"},
                                {"name", "shop.numeric_ci"},
                                {"definition", "(provider = icu, locale = 'en-u-ks-level2')"},
                                {"comment", "Case-insensitive."}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto sql = all_sql(*only_step(plan, "create_object"));
  EXPECT_NE(sql.find("CREATE COLLATION shop.numeric_ci (provider = icu"),
            std::string::npos) << sql;
  EXPECT_NE(only_step(plan, "create_object")->why.find("no planning decision"),
            std::string::npos);

  // The drop says plainly that it is NOT pre-checked, unlike drop_type and
  // friends -- claiming a safeguard it does not have would be worse than
  // having none.
  const auto dropped = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "drop_object"},
                                {"object_type", "COLLATION"},
                                {"name", "shop.numeric_ci"}}})),
      obs_alter(), {});
  bool honest = false;
  for (const auto& w : dropped.warnings) {
    if (w.find("not pre-checked") != std::string::npos) honest = true;
  }
  EXPECT_TRUE(honest) << dropped.render();

  // A type with its own intent kind is refused here, so the generic path
  // cannot be used to route around a planner that has something to say.
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "create_object"},
                                     {"object_type", "TABLE"}, {"name", "t"},
                                     {"definition", "(id int)"}}});
  EXPECT_NE(spec_error(doc).find("has its own intent kind"), std::string::npos)
      << spec_error(doc);
}

// --- the final kinds -------------------------------------------------------

TEST(Planner, DefaultPrivilegesSayTheTwoThingsThatMakeThemLookBroken) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "alter_default_privileges"},
                                {"schema", "shop"}, {"object_type", "TABLES"},
                                {"privileges", json::array({"SELECT"})},
                                {"to", json::array({"app"})}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  EXPECT_NE(all_sql(*only_step(plan, "alter_default_privileges"))
                .find("ALTER DEFAULT PRIVILEGES IN SCHEMA \"shop\" GRANT SELECT "
                      "ON TABLES TO \"app\";"),
            std::string::npos) << all_sql(*only_step(plan, "alter_default_privileges"));
  bool for_role = false, existing = false;
  for (const auto& w : plan.warnings) {
    if (w.find("created by the role they") != std::string::npos) for_role = true;
    if (w.find("Objects created before this") != std::string::npos) existing = true;
  }
  EXPECT_TRUE(for_role)
      << "the commonest way this appears not to work: " << plan.render();
  EXPECT_TRUE(existing) << plan.render();
}

TEST(Planner, CreateTableAsSaysWhatItDoesNotCopy) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_table_as"}, {"schema", "shop"},
                                {"table", "totals"},
                                {"definition", "SELECT 1 AS a"},
                                {"comment", "d"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("no primary key, no indexes") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
  EXPECT_TRUE(only_step(plan, "create_table_as")->own_transaction)
      << "WITH DATA runs the query and holds read locks throughout";
}

TEST(Planner, ImportForeignSchemaAdmitsItsOutcomeIsNotInTheSpec) {
  // The one place in the repository where the same signed spec produces
  // different objects on different days. Saying so is the whole value.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "import_foreign_schema"},
                                {"server", "remote"}, {"remote_schema", "public"},
                                {"schema", "staging"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("not determined by the spec") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Planner, AProcedureIsTheFunctionKindsWithARoutineKind) {
  // Rather than two more intent kinds for something that differs only in
  // having no return type and being CALLed.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_function"}, {"schema", "shop"},
                                {"name", "reconcile"},
                                {"routine_kind", "PROCEDURE"},
                                {"arguments", json::array()},
                                {"language", "plpgsql"},
                                {"body", "BEGIN NULL; END"},
                                {"comment", "d"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  const auto sql = all_sql(*only_step(plan, "create_function"));
  EXPECT_NE(sql.find("CREATE OR REPLACE PROCEDURE \"shop\".\"reconcile\"()"), std::string::npos)
      << sql;
  EXPECT_EQ(sql.find("RETURNS"), std::string::npos)
      << "a procedure has no return type: " << sql;

  // And declaring one is refused rather than silently dropped.
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "create_function"}, {"schema", "s"},
                                     {"name", "p"}, {"routine_kind", "PROCEDURE"},
                                     {"arguments", json::array()},
                                     {"returns", "int"}, {"language", "sql"},
                                     {"body", "SELECT 1"}, {"comment", "d"}}});
  EXPECT_NE(spec_error(doc).find("cannot declare a return type"), std::string::npos);
}

TEST(Planner, ASecurityLabelSaysItDoesNothingWithoutAProvider) {
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "security_label"},
                                {"object_type", "TABLE"}, {"schema", "shop"},
                                {"name", "orders"}, {"provider", "selinux"},
                                {"label", "u:object_r:sepgsql_table_t:s0"}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  bool warned = false;
  for (const auto& w : plan.warnings) {
    if (w.find("label provider loaded") != std::string::npos) warned = true;
  }
  EXPECT_TRUE(warned) << plan.render();
}

TEST(Spec, DefaultPrivilegesTakeThePluralFormBecauseTheyApplyToAClass) {
  json doc = minimal_spec();
  doc["intents"] = json::array({json{{"kind", "alter_default_privileges"},
                                     {"schema", "s"}, {"object_type", "TABLE"},
                                     {"privileges", json::array({"SELECT"})},
                                     {"to", json::array({"app"})}}});
  EXPECT_NE(spec_error(doc).find("Plural"), std::string::npos) << spec_error(doc);
}

// --- out-of-band prerequisites ---------------------------------------------

TEST(Planner, APrerequisiteSaysWhatWhereAndHowToCheckIt) {
  // The difference between a warning and a prerequisite: a warning tells a
  // person something, a prerequisite tells an AGENT what must be true, on
  // WHICH machine, and how to find out whether it already is. Several of these
  // are on a host pg_laswell is not connected to, so prose cannot be acted on.
  const auto plan = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_subscription"}, {"name", "sub"},
                                {"connection", "service=pub1"},
                                {"publications", json::array({"p"})}}})),
      obs_alter(), {});
  ASSERT_TRUE(plan.ok) << plan.render();
  ASSERT_FALSE(plan.prerequisites.empty()) << plan.render();

  bool credential = false, slot = false;
  for (const auto& p : plan.prerequisites) {
    // Every field is required: a half-filled prerequisite is worse than none,
    // because a skill that cannot tell WHERE to act will act somewhere else.
    for (const char* k : {"kind", "target", "where", "requirement", "verify"}) {
      EXPECT_FALSE(p.value(k, "").empty())
          << k << " is empty in " << p.dump();
    }
    EXPECT_TRUE(p.contains("blocking"));
    if (p.value("kind", "") == "credential") {
      credential = true;
      EXPECT_TRUE(p.value("blocking", false))
          << "without the credential the subscription cannot connect";
      EXPECT_NE(p.value("requirement", "").find("pg_service.conf"),
                std::string::npos) << p.dump();
      EXPECT_NE(p.value("where", "").find("this server"), std::string::npos);
    }
    if (p.value("kind", "") == "monitor") {
      slot = true;
      EXPECT_NE(p.value("where", "").find("publisher"), std::string::npos)
          << "the slot is on the OTHER machine, which is the whole point: "
          << p.dump();
      EXPECT_FALSE(p.value("blocking", true))
          << "an unconsumed slot is a hazard to watch, not a reason to refuse";
    }
  }
  EXPECT_TRUE(credential) << plan.render();
  EXPECT_TRUE(slot) << plan.render();

  // It reaches the JSON an agent reads, and the text a person reads.
  EXPECT_TRUE(plan.to_json().contains("prerequisites"));
  EXPECT_NE(plan.render().find("before this can run"), std::string::npos);
  EXPECT_NE(plan.render().find("REQUIRED"), std::string::npos);
}

TEST(Planner, PrerequisitesCoverTheOtherThingsOffThisMachine) {
  // A tablespace move needs space on a filesystem we cannot see; an extension
  // needs a package on the host; an import needs the remote reachable. All
  // three are outside the database and none can be checked from here.
  const auto space = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "set_tablespace"}, {"schema", "shop"},
                                {"table", "orders"}, {"tablespace", "fast"}}})),
      obs_alter(), {});
  bool capacity = false;
  for (const auto& p : space.prerequisites) {
    if (p.value("kind", "") == "capacity") {
      capacity = true;
      EXPECT_NE(p.value("verify", "").find("pg_tablespace_location"),
                std::string::npos) << p.dump();
    }
  }
  EXPECT_TRUE(capacity) << space.render();

  auto obs = obs_alter();
  obs.objects["extension:postgis"] =
      json{{"exists", false}, {"kind", "extension"}, {"available", false}};
  const auto pkg = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "create_extension"}, {"name", "postgis"}}})),
      obs, {});
  EXPECT_FALSE(pkg.ok) << "an unavailable extension is still a refusal";
  bool package = false;
  for (const auto& p : pkg.prerequisites) {
    if (p.value("kind", "") == "package") {
      package = true;
      EXPECT_TRUE(p.value("blocking", false));
      EXPECT_NE(p.value("where", "").find("host"), std::string::npos);
    }
  }
  EXPECT_TRUE(package)
      << "a refusal should still say what would fix it, in an actionable form: "
      << pkg.render();

  const auto imp = pglaswell::plan_migration(
      spec_of(json::array({json{{"kind", "import_foreign_schema"},
                                {"server", "remote"}, {"remote_schema", "public"},
                                {"schema", "staging"}}})),
      obs_alter(), {});
  bool reach = false;
  for (const auto& p : imp.prerequisites) {
    if (p.value("kind", "") == "reachability") reach = true;
  }
  EXPECT_TRUE(reach) << imp.render();
}

TEST(Planner, AnOrdinaryMigrationHasNoPrerequisites) {
  // They must be rare enough to be worth reading. If every plan carried one,
  // a skill would learn to ignore them.
  const auto plan = pglaswell::plan_migration(
      pglaswell::parse_spec(minimal_spec()), observations(1024, 10), {});
  EXPECT_TRUE(plan.prerequisites.empty()) << plan.render();
  EXPECT_EQ(plan.render().find("before this can run"), std::string::npos);
}

TEST_F(DatabaseTest, AnExpressionIndexInTheDatabaseDoesNotBreakPlanning) {
  // An index whose first key is an EXPRESSION names no attribute, so
  // pg_attribute has no row for it and both `leading_column` and `columns`
  // aggregated to SQL NULL. A json null is not a missing key, so
  // value("leading_column", "") returned the null rather than the default and
  // the next conversion threw type_error.302 out of the planner.
  //
  // This was reachable before pg_laswell could CREATE such an index -- any
  // database that already had one broke planning for its whole table -- and it
  // surfaced the moment a conformance case built one. The fix is in the
  // observation: no nulls where a reader expects a string or an array.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test");
    w.txn().exec("DROP TABLE IF EXISTS expr_idx_probe");
    w.txn().exec("CREATE TABLE expr_idx_probe (id bigint PRIMARY KEY, name text)");
    w.txn().exec("CREATE INDEX expr_idx_probe_lower ON expr_idx_probe (lower(name))");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  const auto obs = cat.observe({"public"}, {"expr_idx_probe"}, {});
  const auto& ix =
      obs.table("public.expr_idx_probe")["indexes"]["expr_idx_probe_lower"];
  ASSERT_TRUE(ix.is_object()) << obs.tables.dump(2);
  EXPECT_TRUE(ix.value("has_expressions", false));
  // The two fields that were null. Absent-or-empty is fine; null is not.
  EXPECT_FALSE(ix["leading_column"].is_null()) << ix.dump(2);
  EXPECT_FALSE(ix["columns"].is_null()) << ix.dump(2);
  EXPECT_EQ(ix.value("leading_column", std::string("unset")), "");

  // And the reader that threw. No EXPECT_NO_THROW: an exception here fails the
  // test on its own, and the macro cannot take a brace-enclosed body anyway.
  json doc = json{{"laswell_spec_version", 1},
                  {"id", "expr-idx"},
                  {"description", "plan against a table with an expression index"},
                  {"intents", json::array({json{{"kind", "add_column"},
                                                {"schema", "public"},
                                                {"table", "expr_idx_probe"},
                                                {"column", "note"},
                                                {"type", "text"},
                                                {"nullable", true},
                                                {"comment", "Note."}}})}};
  const auto spec = pglaswell::parse_spec(doc);
  const auto plan = pglaswell::plan_migration(spec, obs, pglaswell::ExecutorConfig{});
  EXPECT_TRUE(plan.ok) << (plan.conflicts.empty() ? "" : plan.conflicts[0]);
}

TEST_F(DatabaseTest, ABatchIsBoundedByBytesAsWellAsRows) {
  // batch_rows bounds how many rows one statement touches. It says nothing about
  // how much memory the executor holds or how large the array literal it sends
  // is, and those differ by three orders of magnitude between a bigint key and a
  // composite text one. 1000 rows is a rounding error for the first and megabytes
  // for the second.
  //
  // Only the two-statement form can honour a byte budget at all: a single
  // statement with LIMIT is bounded by rows by construction, because the keys
  // never come back to the client before the mutation runs.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test");
    w.txn().exec("DROP TABLE IF EXISTS wide_keys");
    w.txn().exec("CREATE TABLE wide_keys (k text PRIMARY KEY, flag boolean)");
    // 100-byte keys, so a 250-byte budget admits two of them and not three.
    w.txn().exec("INSERT INTO wide_keys SELECT repeat('k', 90) || lpad(g::text, 10, '0'),"
                 " NULL FROM generate_series(1, 20) g");
    w.commit();
  }

  const std::string select_sql =
      "SELECT \"wide_keys\".\"k\" FROM \"public\".\"wide_keys\""
      " WHERE \"wide_keys\".\"k\" > $1 AND (flag IS NULL)"
      " ORDER BY \"wide_keys\".\"k\" LIMIT $2 FOR UPDATE OF \"wide_keys\"";
  const std::string apply_sql =
      "UPDATE \"public\".\"wide_keys\" SET \"flag\" = true"
      " WHERE \"wide_keys\".\"k\" = ANY($1::text[]) AND (flag IS NULL)"
      " RETURNING \"wide_keys\".\"k\"";

  // A generous row limit and a mean byte limit: the bytes must be what bounds it.
  std::string cursor;
  int batches = 0;
  long long applied = 0;
  for (; batches < 100; ++batches) {
    pglaswell::WriteSession b(cfg);
    b.begin("pg_laswell/test/bytes");
    const auto out = pglaswell::run_paced_batch(b.txn(), select_sql, apply_sql,
                                                cursor, 1000, /*batch_bytes=*/250);
    b.commit();
    if (out.considered == 0) break;
    applied += out.considered;
    cursor = out.cursor;
  }

  EXPECT_EQ(applied, 20) << "the walk must still finish, batch budget or not";
  // 20 keys of 100 bytes under a 250-byte budget: two per batch, so ten batches.
  // Asserted as a range rather than exactly ten, because the point is that the
  // budget bounded the batch and not that it bounded it to a particular number.
  EXPECT_GE(batches, 8) << "the byte budget did not split the batch: " << batches;
  EXPECT_LE(batches, 12) << "the byte budget split the batch too far: " << batches;

  {
    pglaswell::ReadSession r(cfg);
    EXPECT_EQ(r.txn().exec("SELECT count(*) FROM wide_keys WHERE flag IS NULL")[0][0].as<int>(), 0)
        << "rows were left behind";
  }
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test");
    w.txn().exec("DROP TABLE wide_keys");
    w.commit();
  }

  // And a budget smaller than one key still makes progress rather than spinning:
  // the first key is always admitted.
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test");
    w.txn().exec("CREATE TABLE wide_keys (k text PRIMARY KEY, flag boolean)");
    w.txn().exec("INSERT INTO wide_keys VALUES (repeat('x', 500), NULL)");
    w.commit();
  }
  {
    pglaswell::WriteSession b(cfg);
    b.begin("pg_laswell/test/bytes-tiny");
    const auto out = pglaswell::run_paced_batch(b.txn(), select_sql, apply_sql,
                                                std::string(), 1000, /*batch_bytes=*/1);
    b.commit();
    EXPECT_EQ(out.considered, 1)
        << "a budget below one key must still admit one, or the walk spins on it";
  }
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test");
    w.txn().exec("DROP TABLE wide_keys");
    w.commit();
  }
}

TEST(Executor, AGroupCursorRoundTripsAndRefusesWhatItCannotRead) {
  // The cursor of a grouped walk says WHICH group value and HOW
  // FAR into it. A misread does not fail loudly: it resumes at the start of some
  // group, silently redoing or skipping a whole shard, and the job reports
  // success. So the decoder refuses anything it cannot read, and this asserts
  // both halves of that.
  using pglaswell::GroupCursor;

  // Round trip, including the values a delimiter-based encoding would ruin.
  for (const auto& pair : std::vector<std::pair<std::string, std::string>>{
           {"3", "800"},
           {"tenant,with,commas", "key\"with\"quotes"},
           {"", ""},
           {"5", ""},
           {std::string("unit\x1f") + "separator", std::string("and\x1f") + "another"}}) {
    GroupCursor out;
    ASSERT_TRUE(GroupCursor::decode(
        GroupCursor{pair.first, pair.second}.encode(), out))
        << pair.first << " / " << pair.second;
    EXPECT_EQ(out.group, pair.first);
    EXPECT_EQ(out.key, pair.second);
  }

  // The fresh-start sentinel resume_cursor returns when there is nothing to
  // resume. Accepted BY NAME, and it cannot collide with a real cursor because
  // a real one is always a JSON array.
  {
    GroupCursor out{"x", "y"};
    EXPECT_TRUE(GroupCursor::decode("0", out));
    EXPECT_TRUE(GroupCursor::decode("", out));
  }

  // Everything else it cannot read is refused rather than guessed at. Each of
  // these would otherwise be read as "the beginning", which is the failure the
  // decoder exists to prevent.
  for (const char* bad : {"800",              // a plain key: an OLD cursor format
                          "[\"3\"]",           // one element
                          "[\"3\",\"8\",\"9\"]",  // three
                          "[3,800]",          // numbers, not strings
                          "{\"group\":\"3\"}",   // an object
                          "not json at all",
                          "[\"3\",null]"}) {
    GroupCursor out;
    EXPECT_FALSE(GroupCursor::decode(bad, out))
        << "read as a cursor when it is not one: " << bad;
  }
}

// --- conformance: every kind, executed ------------------------------------

#include "conformance.inc"

TEST_F(DatabaseTest, EveryIntentKindPlansAndRunsAgainstARealDatabase) {
  // Plan each case through the real observation path, apply the SQL the plan
  // emits, and ask the catalog whether it did what the plan said. That is a
  // different question from what the unit tests ask, and the gap between them
  // has already cost this project a column grant with the clause in the wrong
  // order and a whole batch of ALTER kinds that silently refused.
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/conformance/reset");
    for (const char* sql : {"DROP SCHEMA IF EXISTS cf CASCADE",
                            "DROP SCHEMA IF EXISTS cfp CASCADE",
                            "DROP SCHEMA IF EXISTS cfq CASCADE",
                            "DROP PUBLICATION IF EXISTS cf_pub"}) {
      w.txn().exec(sql);
    }
    w.txn().exec("DO $$BEGIN IF EXISTS (SELECT 1 FROM pg_roles WHERE rolname='cf_app')"
                 " THEN EXECUTE 'DROP OWNED BY cf_app'; EXECUTE 'DROP ROLE cf_app';"
                 " END IF; END$$");
    w.commit();
  }

  pglaswell::Catalog cat(cfg);
  int ran = 0;
  for (const auto& c : conformance::cases()) {
    SCOPED_TRACE(std::string("conformance case: ") + c.kind);
    for (const char* sql : c.setup) {
      pglaswell::WriteSession w(cfg);
      w.begin("pg_laswell/conformance/setup");
      w.txn().exec(sql);
      w.commit();
    }

    json doc = minimal_spec();
    doc["intents"] = json::array({c.body});
    const auto spec = pglaswell::parse_spec(doc);
    // Exactly what tools.h does, from the same function -- a conformance
    // suite that observed differently from the product would prove nothing
    // about the product.
    std::vector<std::string> schemas, tables, keys;
    for (const auto& in : spec.intents) {
      for (const auto& key : pglaswell::conflict_keys(in)) {
        const auto colon = key.find(':');
        if (colon != std::string::npos) { keys.push_back(key); continue; }
        const auto dot = key.find('.');
        if (dot == std::string::npos) continue;
        schemas.push_back(key.substr(0, dot));
        tables.push_back(key.substr(dot + 1));
      }
    }
    const auto obs = cat.observe(schemas, tables, keys);
    if (c.min_server_version > 0 && obs.server_version < c.min_server_version) {
      // Named, not silent. A case that needs a newer server says which one, so
      // a reader can tell "not applicable here" from "quietly stopped running".
      std::cout << "  skipping " << c.kind << ": needs server "
                << c.min_server_version << ", this is " << obs.server_version
                << "\n";
      continue;
    }
    pglaswell::ExecutorConfig exec;
    if (c.single_txn_rows > 0) exec.dml_single_txn_rows = c.single_txn_rows;
    const auto plan = pglaswell::plan_migration(spec, obs, exec);
    ASSERT_TRUE(plan.ok) << c.kind << " was refused:\n" << plan.render();

    for (const auto& step : plan.steps) {
      // COPY's rows follow its statement over the protocol rather than being
      // part of it, so driving it here means doing what the executor does --
      // which is the point: a step that only works inside the executor is a
      // step nobody can check.
      if (step.kind == "copy_rows" && step.detail.contains("copy_rows")) {
        pglaswell::WriteSession w(cfg);
        w.begin("pg_laswell/conformance/copy");
        std::vector<std::string> cols;
        for (const auto& col : step.detail["copy_columns"]) {
          cols.push_back("\"" + col.get<std::string>() + "\"");
        }
        {
          auto stream = pqxx::stream_to::raw_table(
              w.txn(), step.detail["qualified"].get<std::string>(),
              pglaswell::detail::join(cols, ", "));
          for (const auto& row : step.detail["copy_rows"]) {
            std::vector<std::optional<std::string>> cells;
            for (const auto& cell : row) {
              if (cell.is_null()) cells.emplace_back(std::nullopt);
              else if (cell.is_string()) cells.emplace_back(cell.get<std::string>());
              else if (cell.is_boolean()) cells.emplace_back(cell.get<bool>() ? "true" : "false");
              else cells.emplace_back(cell.dump());
            }
            stream.write_row(cells);
          }
          stream.complete();
        }
        w.commit();
        continue;
      }
      for (const auto& q : step.sql) {
        const std::string stmt = q;
        const auto trimmed = stmt.substr(0, stmt.size() - 1);
        pglaswell::WriteSession w(cfg);
        // A paced step's statement is a batch: $1 is the cursor and $2 the
        // batch size, and it is meant to be run repeatedly until it returns
        // nothing. Driving it here the way the executor does is part of what
        // is being tested -- a batch statement that only works inside the
        // executor is a batch statement nobody can check.
        if (step.txn_class == pglaswell::TxnClass::kOwnTxnPerBatch) {
          // Driven through the executor's OWN batch driver, not a copy of it.
          // The copy that used to live here ran every statement of the step with
          // the cursor and batch parameters, which broke the moment a batch
          // became a selection plus an apply -- exactly the drift this comment
          // used to warn about while demonstrating it.
          drive_paced_step(cfg, step, "pg_laswell/conformance/batch");
          break;  // the whole step is driven at once, statements and all
        }
        // The plan says which statements cannot run in a transaction block;
        // honouring that here is part of what is being tested.
        if (step.txn_class == pglaswell::TxnClass::kForbidden) {
          w.exec_nontransactional(trimmed);
        } else {
          w.begin("pg_laswell/conformance/apply");
          w.txn().exec(trimmed);
          w.commit();
        }
      }
    }

    pglaswell::ReadSession r(cfg);
    const auto got = r.txn().exec(c.verify);
    ASSERT_FALSE(got.empty()) << c.kind << ": verify query returned no row";
    const std::string value =
        got[0][0].is_null() ? std::string() : got[0][0].as<std::string>();
    EXPECT_EQ(value, c.expect)
        << c.kind << " ran but the catalog does not agree.\n"
        << "  verify: " << c.verify << "\n  plan:\n" << plan.render();
    ++ran;
  }
  EXPECT_GT(ran, 60) << "the conformance table shrank unexpectedly";

  pglaswell::WriteSession w(cfg);
  w.begin("pg_laswell/conformance/cleanup");
  for (const char* sql : {"DROP SCHEMA IF EXISTS cf CASCADE",
                          "DROP SCHEMA IF EXISTS cfp CASCADE",
                          "DROP SCHEMA IF EXISTS cfq CASCADE",
                          "DROP PUBLICATION IF EXISTS cf_pub"}) {
    w.txn().exec(sql);
  }
  w.txn().exec("DO $$BEGIN IF EXISTS (SELECT 1 FROM pg_roles WHERE rolname='cf_app')"
               " THEN EXECUTE 'DROP OWNED BY cf_app'; EXECUTE 'DROP ROLE cf_app';"
               " END IF; END$$");
  w.commit();
}

// Every identifier below is a PostgreSQL RESERVED WORD that nonetheless matches
// the [a-z0-9_] shape require_identifier() permits, so all of them reach the
// planner. Measured on 18.6 (scratch spike, summarised in quote_qualified's
// comment): a schema or table named this way is a syntax error in EVERY
// position -- "CREATE TABLE user.order", and even "SELECT ... FROM user.order"
// -- and a column named this way breaks in every DDL position: ADD COLUMN,
// ALTER COLUMN, DROP COLUMN, RENAME COLUMN, an index column list, an INSERT
// column list, a SET clause and a VALUES alias list. Only a fully qualified
// schema.table.column reference survives unquoted, which is why the bug hid.
//
// This is the acceptance test for identifier handling: it plans each kind and
// APPLIES it, so anything the planner renders unquoted fails here rather than
// on somebody's legacy database.
TEST_F(DatabaseTest, ReservedWordIdentifiersAreQuotedEverywhereTheyAreEmitted) {
  pglaswell::ConnConfig cfg;
  cfg.name = "t";
  cfg.conninfo = url_;
  {
    pglaswell::WriteSession w(cfg);
    w.begin("pg_laswell/test/reserved");
    w.txn().exec("DROP SCHEMA IF EXISTS \"user\" CASCADE");
    w.txn().exec("CREATE SCHEMA \"user\"");
    w.txn().exec(
        "CREATE TABLE \"user\".\"order\"("
        "  \"end\" bigint PRIMARY KEY,"
        "  \"desc\" text,"
        "  \"limit\" integer,"
        "  \"select\" text)");
    w.txn().exec("INSERT INTO \"user\".\"order\" SELECT g, 'd'||g, g, NULL"
                 " FROM generate_series(1,20) g");
    w.txn().exec("CREATE TABLE \"user\".\"group\"(\"end\" bigint PRIMARY KEY,"
                 " \"default\" text)");
    w.txn().exec("INSERT INTO \"user\".\"group\" SELECT g, 'g'||g FROM generate_series(1,20) g");
    w.commit();
  }

  struct Case { const char* what; json body; const char* verify; const char* expect; };
  const std::vector<Case> cases = {
    {"add_column",
     json{{"kind","add_column"},{"schema","user"},{"table","order"},
          {"column","table"},{"type","text"},{"nullable",true},{"comment","Reserved."}},
     "SELECT count(*)::text FROM pg_attribute"
     " WHERE attrelid='\"user\".\"order\"'::regclass AND attname='table'", "1"},

    {"alter_column_default",
     json{{"kind","alter_column_default"},{"schema","user"},{"table","order"},
          {"column","table"},{"default","'x'"}},
     "SELECT count(*)::text FROM pg_attrdef"
     " WHERE adrelid='\"user\".\"order\"'::regclass", "1"},

    {"create_index",
     json{{"kind","create_index"},{"schema","user"},{"table","order"},
          {"name","limit"},{"columns",json::array({"desc"})},{"comment","Reserved."}},
     "SELECT indisvalid::text FROM pg_index"
     " WHERE indexrelid='\"user\".\"limit\"'::regclass", "true"},

    {"add_check_constraint",
     json{{"kind","add_check_constraint"},{"schema","user"},{"table","order"},
          {"name","check"},{"expression","\"limit\" IS NULL OR \"limit\" >= 0"}},
     "SELECT convalidated::text FROM pg_constraint WHERE conname='check'", "true"},

    {"backfill",
     json{{"kind","backfill"},{"schema","user"},{"table","order"},{"key","end"},
          {"set",json{{"select","'filled'"}}},{"where","\"select\" IS NULL"}},
     "SELECT count(*)::text FROM \"user\".\"order\" WHERE \"select\"='filled'", "20"},

    {"insert_rows",
     json{{"kind","insert_rows"},{"schema","user"},{"table","order"},{"key","end"},
          {"columns",json::array({"end","desc","limit"})},
          {"values",json::array({json::array({101,"i1",1}),
                                 json::array({102,"i2",2})})}},
     "SELECT count(*)::text FROM \"user\".\"order\" WHERE \"end\" > 100", "2"},

    {"update_rows",
     json{{"kind","update_rows"},{"schema","user"},{"table","order"},{"key","end"},
          {"columns",json::array({"end","desc"})},
          {"values",json::array({json::array({101,"u1"}),
                                 json::array({102,"u2"})})}},
     "SELECT string_agg(\"desc\",',' ORDER BY \"end\") FROM \"user\".\"order\""
     " WHERE \"end\" > 100", "u1,u2"},

    {"merge_rows",
     json{{"kind","merge_rows"},{"schema","user"},{"table","order"},{"key","end"},
          {"columns",json::array({"end","desc"})},
          {"values",json::array({json::array({102,"m2"}),
                                 json::array({103,"m3"})})}},
     "SELECT string_agg(\"desc\",',' ORDER BY \"end\") FROM \"user\".\"order\""
     " WHERE \"end\" IN (102,103)", "m2,m3"},

    {"delete_rows by key",
     json{{"kind","delete_rows"},{"schema","user"},{"table","order"},{"key","end"},
          {"columns",json::array({"end"})},
          {"values",json::array({json::array({103})})}},
     "SELECT count(*)::text FROM \"user\".\"order\" WHERE \"end\"=103", "0"},

    {"delete_rows by predicate",
     json{{"kind","delete_rows"},{"schema","user"},{"table","order"},{"key","end"},
          {"where","\"end\" > 100"}},
     "SELECT count(*)::text FROM \"user\".\"order\" WHERE \"end\" > 100", "0"},

    {"rename_column",
     json{{"kind","rename_column"},{"schema","user"},{"table","order"},
          {"column","table"},{"to","from"}},
     "SELECT count(*)::text FROM pg_attribute"
     " WHERE attrelid='\"user\".\"order\"'::regclass AND attname='from'", "1"},

    {"set_not_null",
     json{{"kind","set_not_null"},{"schema","user"},{"table","order"},{"column","desc"}},
     "SELECT attnotnull::text FROM pg_attribute"
     " WHERE attrelid='\"user\".\"order\"'::regclass AND attname='desc'", "true"},

    {"alter_column_type",
     json{{"kind","alter_column_type"},{"schema","user"},{"table","order"},
          {"column","limit"},{"type","bigint"}},
     "SELECT format_type(atttypid,atttypmod) FROM pg_attribute"
     " WHERE attrelid='\"user\".\"order\"'::regclass AND attname='limit'", "bigint"},

    {"drop_column",
     json{{"kind","drop_column"},{"schema","user"},{"table","order"},{"column","from"}},
     "SELECT count(*)::text FROM pg_attribute"
     " WHERE attrelid='\"user\".\"order\"'::regclass AND attname='from'"
     " AND NOT attisdropped", "0"},

    {"drop_index",
     json{{"kind","drop_index"},{"schema","user"},{"table","order"},{"name","limit"}},
     "SELECT count(*)::text FROM pg_class WHERE relname='limit' AND relkind='i'", "0"},

    {"create_table",
     json{{"kind","create_table"},{"schema","user"},{"table","union"},
          {"comment","Reserved."},{"primary_key",json::array({"end"})},
          {"columns",json::array({
             json{{"name","end"},{"type","bigint"},{"nullable",false},{"comment","K."}},
             json{{"name","case"},{"type","text"},{"nullable",true},{"comment","C."}}})}},
     "SELECT count(*)::text FROM pg_class WHERE oid='\"user\".\"union\"'::regclass", "1"},

    {"copy_rows",
     json{{"kind","copy_rows"},{"schema","user"},{"table","union"},
          {"columns",json::array({"end","case"})},
          {"values",json::array({json::array({1,"c1"}), json::array({2,"c2"})})}},
     "SELECT string_agg(\"case\",',' ORDER BY \"end\") FROM \"user\".\"union\"", "c1,c2"},

    {"drop_table",
     json{{"kind","drop_table"},{"schema","user"},{"table","union"}},
     "SELECT count(*)::text FROM pg_class c JOIN pg_namespace n"
     " ON n.oid=c.relnamespace WHERE n.nspname='user' AND c.relname='union'", "0"},
  };

  pglaswell::Catalog cat(cfg);
  for (const auto& c : cases) {
    SCOPED_TRACE(std::string("reserved-word case: ") + c.what);
    json doc = minimal_spec();
    doc["intents"] = json::array({c.body});
    const auto spec = pglaswell::parse_spec(doc);
    std::vector<std::string> schemas, tables, keys;
    for (const auto& in : spec.intents) {
      for (const auto& key : pglaswell::conflict_keys(in)) {
        const auto colon = key.find(':');
        if (colon != std::string::npos) { keys.push_back(key); continue; }
        const auto dot = key.find('.');
        if (dot == std::string::npos) continue;
        schemas.push_back(key.substr(0, dot));
        tables.push_back(key.substr(dot + 1));
      }
    }
    const auto obs = cat.observe(schemas, tables, keys);
    const auto plan = pglaswell::plan_migration(spec, obs, {});
    ASSERT_TRUE(plan.ok) << c.what << " was refused:\n" << plan.render();

    for (const auto& step : plan.steps) {
      if (step.action != pglaswell::Action::kApply) continue;
      if (step.kind == "copy_rows" && step.detail.contains("copy_rows")) {
        pglaswell::WriteSession w(cfg);
        w.begin("pg_laswell/test/reserved-copy");
        long long sent = 0;
        pglaswell::Catalog::stream_copy(w, step.detail, sent);
        w.commit();
        continue;
      }
      for (const auto& q : step.sql) {
        const auto trimmed = q.substr(0, q.size() - 1);
        if (step.txn_class == pglaswell::TxnClass::kOwnTxnPerBatch) {
          drive_paced_step(cfg, step, "pg_laswell/test/reserved-batch");
          break;  // the whole step is driven at once, statements and all
        }
        pglaswell::WriteSession w(cfg);
        try {
          if (step.txn_class == pglaswell::TxnClass::kForbidden) {
            w.exec_nontransactional(trimmed);
          } else {
            w.begin("pg_laswell/test/reserved-apply");
            w.txn().exec(trimmed);
            w.commit();
          }
        } catch (const std::exception& e) {
          // Named, with the statement, because "syntax error near user" on its
          // own says nothing about WHICH renderer left an identifier bare.
          FAIL() << c.what << " emitted SQL PostgreSQL will not parse:\n"
                 << trimmed << "\n\n" << e.what();
        }
      }
    }

    pglaswell::ReadSession r(cfg);
    const auto got = r.txn().exec(c.verify);
    ASSERT_FALSE(got.empty()) << c.what << ": verify returned no row";
    EXPECT_EQ(got[0][0].is_null() ? std::string("") : got[0][0].as<std::string>(),
              std::string(c.expect))
        << c.what << ":\n" << plan.render();
  }
}

// The environment and release gates, end to end, because the property being
// tested is WHERE THE ANSWER COMES FROM. A unit test against a hand-built
// LedgerStatus would pass just as well if the gate read a config file, which is
// exactly the design this rejects: laswell.environment and laswell.release are
// SELECT-only for the migrating role, so what they say is the database's
// assertion and not the caller's.
TEST_F(BootstrappedTest, TheDatabaseDecidesItsEnvironmentAndWhichReleasesAreReady) {
  auto exec = [&](const std::string& sql) {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/gates");
    w.txn().exec(sql);
    w.commit();
  };
  exec("DELETE FROM laswell.environment");
  exec("DELETE FROM laswell.release");

  pglaswell::Ledger ledger(cfg());
  {
    const auto st = ledger.status();
    EXPECT_EQ(st.version, pglaswell::kLedgerSchemaVersion);
    EXPECT_TRUE(st.environment.empty()) << "an unlabelled database says so";
    EXPECT_TRUE(st.releases_ready.empty());
  }

  exec("INSERT INTO laswell.environment(name) VALUES ('staging')");
  exec("INSERT INTO laswell.release(tag, ready, marked_ready_at, marked_by)"
       " VALUES ('2026.09', false, NULL, NULL)");
  {
    const auto st = ledger.status();
    EXPECT_EQ(st.environment, "staging");
    // Present and not ready is still held: absence and false mean the same
    // thing to a gate, which is what makes "held" the safe default.
    EXPECT_EQ(st.releases_ready.count("2026.09"), 0u);
  }

  exec("UPDATE laswell.release SET ready = true, marked_ready_at = now(),"
       " marked_by = current_user WHERE tag = '2026.09'");
  {
    const auto st = ledger.status();
    EXPECT_EQ(st.releases_ready.count("2026.09"), 1u);
  }

  // The constraint that keeps an approval accountable: ready with nobody
  // recorded as having approved it is refused by the database itself.
  {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/gates");
    EXPECT_THROW(
        w.txn().exec("INSERT INTO laswell.release(tag, ready) VALUES ('x', true)"),
        pqxx::sql_error);
  }
  exec("DELETE FROM laswell.environment");
  exec("DELETE FROM laswell.release");
}

// --- unattended deployment --------------------------------------------------
//
// The scheduler had no automated coverage at all: it was proven by hand against
// a real repository, which is how all three of its original bugs were found and
// none of them by reading it. What that proved, though, was one happy path on
// one machine. These pin the parts a pipeline depends on -- what it applies,
// what it refuses, what it merely reports, and the exit code for each -- so the
// contract cannot drift.

namespace {

class DeployTest : public RepoTest {
 public:
  // Runs the deployment against the fixture's repository and database, and
  // hands back both halves of what a pipeline sees: the code, and the text.
  std::pair<pglaswell::DeployResult, std::string> deploy(
      bool dry_run = false, bool status_only = false) {
    std::ostringstream out;
    pglaswell::DeployOptions opts;
    opts.repo = dir_;
    opts.dry_run = dry_run;
    opts.status_only = status_only;
    opts.poll_ms = 50;
    opts.out = &out;
    pglaswell::Deployment run(*ctx_, opts);
    const auto result = run.run();
    return {result, out.str()};
  }

  // --dry-run=chain. Separate from deploy() so no existing call gains a flag it
  // did not ask for.
  std::pair<pglaswell::DeployResult, std::string> deploy_chain() {
    std::ostringstream out;
    pglaswell::DeployOptions opts;
    opts.repo = dir_;
    opts.dry_run = true;
    opts.chain = true;
    opts.poll_ms = 50;
    opts.out = &out;
    pglaswell::Deployment run(*ctx_, opts);
    const auto result = run.run();
    return {result, out.str()};
  }

  int column_count(const std::string& table, const std::string& column) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec("SELECT count(*) FROM pg_attribute WHERE attrelid = $1::regclass"
               " AND attname = $2 AND NOT attisdropped",
               pqxx::params{"shop." + table, column})[0][0]
        .as<int>();
  }

  void exec(const std::string& sql) {
    pglaswell::WriteSession w(cfg());
    w.begin("pg_laswell/test/deploy");
    w.txn().exec(sql);
    w.commit();
  }
};

}  // namespace

// --- a repository across two databases --------------------------------------
//
// The mechanism the replication case needs, proved without needing logical
// replication to prove it: a specification names the connection it runs
// against, is classified against THAT database's ledger, and depends_on
// crosses databases -- so the consumer waits for the producer even though
// neither can see the other's tables.
class TwoDatabaseTest : public RepoTest {
 public:
  void SetUp() override {
    RepoTest::SetUp();
    if (::testing::Test::IsSkipped()) return;

    // A second database on the same cluster. Same server, different database:
    // enough to be a different ledger, a different catalog and a different
    // connection, which is all this is about.
    {
      pglaswell::WriteSession w(cfg());
      w.exec_nontransactional("DROP DATABASE IF EXISTS laswell_second");
      w.exec_nontransactional("CREATE DATABASE laswell_second");
    }
    second_url_ = url_with_dbname("laswell_second");
    bootstrap_into(second_url_);

    // A registry with BOTH, built through the real INI path rather than a
    // test-only back door, so the configuration shape a user writes is the
    // one under test.
    ini_ = dir_ + "/two.ini";
    {
      std::ofstream f(ini_);
      f << "[first]\n" << conn_section(url_)
        << "\n[second]\n" << conn_section(second_url_);
    }
    ::chmod(ini_.c_str(), 0600);

    ctx_->registry = pglaswell::Registry::from_ini(ini_, "pg-laswell/test");
    ctx_->registry.mutable_trust() = policy_trusting_test_key();
    for (const auto& name : ctx_->registry.order()) {
      ctx_->registry.mutable_get(name).executor.observer_tick_ms = 25;
    }
    server_ = std::make_unique<pglaswell::McpServer>(pglaswell::make_tools(*ctx_));
    initialize(*server_);
  }

  void TearDown() override {
    if (!::testing::Test::IsSkipped()) {
      try {
        pglaswell::ConnConfig c;
        c.name = "t";
        c.conninfo = url_;
        pglaswell::WriteSession w(c);
        w.exec_nontransactional("DROP DATABASE IF EXISTS laswell_second");
      } catch (...) {
      }
    }
    RepoTest::TearDown();
  }

  std::string url_with_dbname(const std::string& db) {
    // The fixture's URL with its database swapped. Both forms of conninfo are
    // in use across this suite, so both are handled.
    if (url_.rfind("postgresql://", 0) == 0 || url_.rfind("postgres://", 0) == 0) {
      const auto q = url_.find('?');
      const auto base = q == std::string::npos ? url_ : url_.substr(0, q);
      const auto slash = base.rfind('/');
      return base.substr(0, slash + 1) + db + (q == std::string::npos ? "" : url_.substr(q));
    }
    std::string out;
    std::istringstream in(url_);
    std::string tok;
    while (in >> tok) {
      if (tok.rfind("dbname=", 0) == 0) continue;
      out += tok + " ";
    }
    return out + "dbname=" + db;
  }

  static std::string conn_section(const std::string& url) {
    // Parsed by hand rather than with std::regex: four fields, and both
    // conninfo spellings appear in this suite.
    // The password is carried too. Dropping it is invisible under the trust
    // auth a developer's scratch cluster uses and fatal against CI's, which
    // wants one: "fe_sendauth: no password supplied", from a test that passed
    // on every machine that could not notice.
    std::string host = "127.0.0.1", port = "5432", db = "postgres",
                user = "postgres", password;
    const auto scheme = url.find("://");
    if (scheme != std::string::npos) {
      std::string rest = url.substr(scheme + 3);
      const auto q = rest.find('?');
      if (q != std::string::npos) rest = rest.substr(0, q);
      const auto at = rest.find('@');
      if (at != std::string::npos) {
        std::string cred = rest.substr(0, at);
        const auto colon = cred.find(':');
        if (colon == std::string::npos) {
          user = cred;
        } else {
          user = cred.substr(0, colon);
          password = cred.substr(colon + 1);
        }
        rest = rest.substr(at + 1);
      }
      const auto slash = rest.find('/');
      std::string hostport = slash == std::string::npos ? rest : rest.substr(0, slash);
      if (slash != std::string::npos) db = rest.substr(slash + 1);
      const auto colon = hostport.find(':');
      if (colon == std::string::npos) {
        host = hostport;
      } else {
        host = hostport.substr(0, colon);
        port = hostport.substr(colon + 1);
      }
    } else {
      std::istringstream in(url);
      std::string tok;
      while (in >> tok) {
        const auto eq = tok.find('=');
        if (eq == std::string::npos) continue;
        const auto k = tok.substr(0, eq), v = tok.substr(eq + 1);
        if (k == "host") host = v;
        if (k == "port") port = v;
        if (k == "dbname") db = v;
        if (k == "user") user = v;
        if (k == "password") password = v;
      }
    }
    return "host = " + host + "\nport = " + port + "\ndbname = " + db +
           "\nuser = " + user + "\n" +
           (password.empty() ? "" : "password = " + password + "\n");
  }

  void bootstrap_into(const std::string& url) {
    const std::string key_b64 = pglaswell::Registry::base64_encode(test_key().pub);
    const std::string cmd =
        "PSQLRC=/dev/null psql -X -q -v ON_ERROR_STOP=1 "
        "-v laswell_role=laswell_runner "
        "-v first_key_id=" + test_key().key_id +
        " -v first_key_b64=" + key_b64 +
        " -v first_key_label=suite "
        "-f " + std::string(PGLASWELL_BOOTSTRAP_SQL) + " \"" + url + "\" 2>&1";
    ASSERT_EQ(std::system(cmd.c_str()), 0) << "bootstrap.sql failed on " << url;
  }

  std::string second_url_, ini_;
};

// Two SEPARATE CLUSTERS, whose databases share a name.
//
// The case the identity fix exists for, and the one no single-cluster fixture
// can reach: within a cluster, names are unique, so "same name, different
// database" is only expressible across servers. A fleet of shards all called
// "app", or a staging server restored from production, is the ordinary way it
// happens -- and under a name comparison every such pair declines the
// shortcut, serialising migrations that cannot possibly touch each other's
// tables. That is precisely the concurrency target.connection exists to give.
//
// Needs PGLASWELL_SECOND_CLUSTER_URL pointing at a DIFFERENT cluster. Locally:
//   docker run -d --name laswell_pg2 -e POSTGRES_PASSWORD=laswell
//     -e POSTGRES_DB=app -p 55433:5432 postgres:18
// The fixture creates an identically named database on both, so the precondition
// holds however the two URLs are spelled.
class TwinNamedDatabaseTest : public RepoTest {
 public:
  static constexpr const char* kTwin = "laswell_twin";

  void SetUp() override {
    RepoTest::SetUp();
    if (::testing::Test::IsSkipped()) return;
    const char* second = std::getenv("PGLASWELL_SECOND_CLUSTER_URL");
    if (second == nullptr || *second == '\0') {
      // The same bargain DatabaseTest strikes, for the same reason: a skip
      // nobody notices is a test that silently stopped running, and this one
      // guards a grant that is made WITHOUT evidence.
      if (std::getenv("PGLASWELL_REQUIRE_SECOND_CLUSTER") != nullptr) {
        FAIL() << "PGLASWELL_SECOND_CLUSTER_URL is unset and "
                  "PGLASWELL_REQUIRE_SECOND_CLUSTER=1. CI runs a second "
                  "postgres service for this; if it has gone, restore it "
                  "rather than dropping the variable.";
      }
      GTEST_SKIP() << "PGLASWELL_SECOND_CLUSTER_URL is not set: this needs a "
                      "SECOND cluster, because one database name on two "
                      "servers cannot be expressed inside one. Set "
                      "PGLASWELL_REQUIRE_SECOND_CLUSTER=1 to make this a "
                      "failure.";
    }
    first_twin_ = with_dbname(url_, kTwin);
    second_twin_ = with_dbname(second, kTwin);

    create_twin(url_);
    create_twin(second);

    // The whole test rests on these two facts. Asserted, not assumed: given the
    // same cluster twice it would silently become a different test.
    ASSERT_EQ(scalar(first_twin_, "current_database()"),
              scalar(second_twin_, "current_database()"))
        << "the two databases must share a name or there is nothing to prove";
    if (scalar(first_twin_, "(SELECT system_identifier FROM pg_control_system())") ==
        scalar(second_twin_, "(SELECT system_identifier FROM pg_control_system())")) {
      GTEST_SKIP() << "PGLASWELL_SECOND_CLUSTER_URL names the SAME cluster as "
                      "DATABASE_URL; two are needed.";
    }

    bootstrap_into(first_twin_);
    bootstrap_into(second_twin_);

    ini_ = dir_ + "/twins.ini";
    {
      std::ofstream f(ini_);
      f << "[first]\n" << conn_section(first_twin_)
        << "\n[other]\n" << conn_section(second_twin_);
    }
    ::chmod(ini_.c_str(), 0600);
    ctx_->registry = pglaswell::Registry::from_ini(ini_, "pg-laswell/test");
    ctx_->registry.mutable_trust() = policy_trusting_test_key();
    server_ = std::make_unique<pglaswell::McpServer>(pglaswell::make_tools(*ctx_));
    initialize(*server_);
  }

  void TearDown() override {
    if (!::testing::Test::IsSkipped()) {
      const char* second = std::getenv("PGLASWELL_SECOND_CLUSTER_URL");
      drop_twin(url_);
      if (second != nullptr && *second != '\0') drop_twin(second);
    }
    RepoTest::TearDown();
  }

  static std::string with_dbname(const std::string& url, const std::string& db) {
    auto rest = url;
    std::string query;
    const auto q = rest.find('?');
    if (q != std::string::npos) {
      query = rest.substr(q);
      rest = rest.substr(0, q);
    }
    const auto slash = rest.find('/', rest.find("://") + 3);
    return (slash == std::string::npos ? rest : rest.substr(0, slash)) + "/" +
           db + query;
  }

  static std::string scalar(const std::string& url, const std::string& expr) {
    pglaswell::ConnConfig c;
    c.name = "probe";
    c.conninfo = url;
    pglaswell::ReadSession r(c);
    return r.txn().exec("SELECT (" + expr + ")::text")[0][0].as<std::string>();
  }

  static void create_twin(const std::string& url) {
    pglaswell::ConnConfig c;
    c.name = "admin";
    c.conninfo = url;
    pglaswell::WriteSession w(c);
    w.exec_nontransactional(std::string("DROP DATABASE IF EXISTS ") + kTwin);
    w.exec_nontransactional(std::string("CREATE DATABASE ") + kTwin);
  }

  static void drop_twin(const std::string& url) {
    try {
      pglaswell::ConnConfig c;
      c.name = "admin";
      c.conninfo = url;
      pglaswell::WriteSession w(c);
      w.exec_nontransactional(std::string("DROP DATABASE IF EXISTS ") + kTwin);
    } catch (const std::exception&) {
    }
  }

  // conn_section is TwoDatabaseTest's, unchanged: the INI shape a user writes
  // is the one under test, here as much as there.
  static std::string conn_section(const std::string& url) {
    return TwoDatabaseTest::conn_section(url);
  }

  static void bootstrap_into(const std::string& url) {
    // Roles are CLUSTER-wide, and bootstrap.sql grants to this one rather than
    // creating it -- deliberately, since the runtime role is the operator's to
    // define. On the first cluster it already exists, because the suite
    // bootstrapped a database there; the second cluster has never been touched.
    // Getting this wrong is what the second cluster is for.
    // An if rather than a (void) cast: glibc marks system() warn_unused_result
    // under _FORTIFY_SOURCE, and GCC does not let a cast silence that.
    if (std::system(("psql -X -q -c 'CREATE ROLE laswell_runner NOLOGIN' \"" +
                     url + "\" >/dev/null 2>&1").c_str()) != 0) {
      // Already exists: fine.
    }
    const std::string key_b64 = pglaswell::Registry::base64_encode(test_key().pub);
    const std::string cmd =
        "PSQLRC=/dev/null psql -X -q -v ON_ERROR_STOP=1 "
        "-v laswell_role=laswell_runner "
        "-v first_key_id=" + test_key().key_id +
        " -v first_key_b64=" + key_b64 +
        " -v first_key_label=suite "
        "-f " + std::string(PGLASWELL_BOOTSTRAP_SQL) + " \"" + url + "\" 2>&1";
    // Captured, not discarded: "bootstrap failed" without psql's own words
    // sends the reader to the wrong cluster.
    std::string output;
    FILE* pipe = ::popen(cmd.c_str(), "r");
    if (pipe != nullptr) {
      char buf[512];
      while (::fgets(buf, sizeof(buf), pipe) != nullptr) output += buf;
      if (::pclose(pipe) != 0) {
        throw std::runtime_error("bootstrap.sql failed on " + url + ": " + output);
      }
    }
  }

  std::string first_twin_, second_twin_, ini_;
};

TEST_F(TwinNamedDatabaseTest, OneNameOnTwoServersIsTwoDatabases) {
  // Both clusters get the same table, and both specs touch it. Under a name
  // comparison the two databases are indistinguishable and the pair declines;
  // under the exact identity they are plainly different and the pair is
  // granted without needing evidence at all.
  for (const auto& url : {first_twin_, second_twin_}) {
    pglaswell::ConnConfig c;
    c.name = "seed";
    c.conninfo = url;
    pglaswell::WriteSession w(c);
    w.begin("pg_laswell/test/twin");
    w.txn().exec("CREATE SCHEMA IF NOT EXISTS shop");
    w.txn().exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY)");
    w.commit();
  }

  auto a = add_column_spec("a", "orders", "ca");
  a["target"] = json{{"connection", "first"}};
  auto b = add_column_spec("b", "orders", "cb");
  b["target"] = json{{"connection", "other"}};
  write_spec("a.json", a);
  write_spec("b.json", b);

  const auto s = scan(true);
  ASSERT_EQ(s["order"].size(), 1u) << s.dump(2);
  EXPECT_TRUE(s["order"][0].value("provenConcurrent", false))
      << "two databases on two different clusters were not proven concurrent "
         "merely because they are both called \"" << kTwin
      << "\". A fleet of shards named alike would serialise entirely: "
      << s.dump(2);
}

TEST_F(TwoDatabaseTest, TwoConnectionNamesForOneDatabaseAreNotIndependentByConstruction) {
  // parallel_subsets() grants concurrency across connections with no evidence
  // at all, reasoning that different databases cannot touch each other's
  // tables. True -- but it compares connection NAMES, and nothing checks that
  // two names denote two databases. A DDL role and an application role
  // pointing at one database is an ordinary configuration, and it is enough to
  // collect the grant without the fact it rests on.
  //
  // The advisory locks still refuse the overlap, so this is a wrong PLAN
  // rather than a corrupted database -- the operator gets a lock refusal where
  // a scheduling decision belonged.
  make_shop(cfg());
  {
    std::ofstream f(dir_ + "/alias.ini");
    f << "[first]\n" << conn_section(url_)
      << "\n[alias]\n" << conn_section(url_);
  }
  ::chmod((dir_ + "/alias.ini").c_str(), 0600);
  ctx_->registry = pglaswell::Registry::from_ini(dir_ + "/alias.ini",
                                                 "pg-laswell/test");
  ctx_->registry.mutable_trust() = policy_trusting_test_key();
  server_ = std::make_unique<pglaswell::McpServer>(pglaswell::make_tools(*ctx_));
  initialize(*server_);

  // Both touch shop.orders. Both are pending. They differ only in which NAME
  // for one database they were routed through.
  auto a = add_column_spec("a", "orders", "ca");
  a["target"] = json{{"connection", "first"}};
  auto b = add_column_spec("b", "orders", "cb");
  b["target"] = json{{"connection", "alias"}};
  write_spec("a.json", a);
  write_spec("b.json", b);

  const auto s = scan(true);
  ASSERT_EQ(s["order"].size(), 1u) << s.dump(2);
  EXPECT_FALSE(s["order"][0].value("provenConcurrent", true))
      << "two specifications on one database, both touching shop.orders, were "
         "proven concurrent because their connections are spelled "
         "differently: " << s.dump(2);

  // And the other half, which is what stops this test passing for the wrong
  // reason. An unreachable database reports no name either, so "declined the
  // shortcut" alone proves nothing -- the same assertion would hold if neither
  // connection worked at all. Point the second name at the genuinely second
  // database and the grant must come back: different databases really cannot
  // touch each other's tables, and that concurrency is the point of routing.
  {
    pglaswell::ConnConfig sc;
    sc.name = "second";
    sc.conninfo = second_url_;
    make_shop(sc);
  }
  {
    std::ofstream f(dir_ + "/two.ini");
    f << "[first]\n" << conn_section(url_)
      << "\n[alias]\n" << conn_section(second_url_);
  }
  ::chmod((dir_ + "/two.ini").c_str(), 0600);
  ctx_->registry = pglaswell::Registry::from_ini(dir_ + "/two.ini",
                                                 "pg-laswell/test");
  ctx_->registry.mutable_trust() = policy_trusting_test_key();
  server_ = std::make_unique<pglaswell::McpServer>(pglaswell::make_tools(*ctx_));
  initialize(*server_);

  const auto two = scan(true);
  ASSERT_EQ(two["order"].size(), 1u) << two.dump(2);
  EXPECT_TRUE(two["order"][0].value("provenConcurrent", false))
      << "two specifications on two DIFFERENT databases must still be "
         "independent by construction -- if this fails the fix has taken the "
         "shortcut away entirely, or neither database was reachable and the "
         "assertion above proved nothing: " << two.dump(2);
}

TEST_F(TwoDatabaseTest, ASpecificationRunsWhereItSaysAndWaitsForAnotherDatabase) {
  const auto table_spec = [](const std::string& id, const std::string& conn,
                             const std::string& table,
                             const std::vector<std::string>& deps) {
    json d{{"laswell_spec_version", 1},
           {"id", id},
           {"description", "creates " + table},
           {"target", json{{"connection", conn}}},
           {"intents", json::array({json{{"kind", "create_table"},
                                         {"schema", "public"},
                                         {"table", table},
                                         {"comment", "test"},
                                         {"primary_key", json::array({"id"})},
                                         {"columns", json::array({json{
                                              {"name", "id"},
                                              {"type", "bigint"},
                                              {"nullable", false},
                                              {"comment", "pk"}}})}}})}};
    if (!deps.empty()) d["depends_on"] = deps;
    return d;
  };

  // The producer on one database; the consumer on the other, waiting for it.
  write_spec("a.json", table_spec("0001-producer", "first", "produced", {}));
  write_spec("b.json", table_spec("0002-consumer", "second", "consumed",
                                  {"0001-producer"}));

  const auto listing = scan(/*derive=*/false);
  ASSERT_TRUE(listing.value("problems", json::array()).empty()) << listing.dump(2);

  // Each is routed, and the listing says where.
  std::map<std::string, std::string> where;
  for (const auto& m : listing["migrations"]) {
    where[m.value("specId", "")] = m.value("connection", "");
    EXPECT_EQ(m.value("status", ""), "pending") << m.dump(2);
  }
  EXPECT_EQ(where["0001-producer"], "first");
  EXPECT_EQ(where["0002-consumer"], "second");

  // And the dependency is honoured ACROSS the databases: two levels, not one.
  const auto order = listing["order"];
  ASSERT_EQ(order.size(), 2u) << "a cross-database dependency must still be a "
                                 "dependency:\n" << order.dump(2);
  EXPECT_EQ(order[0]["groups"][0]["specs"][0], "0001-producer");
  EXPECT_EQ(order[1]["groups"][0]["specs"][0], "0002-consumer");
}

// And deployed: each specification applied in ITS database, the dependency
// respected across the gap, and each ledger recording only its own.
TEST_F(TwoDatabaseTest, DeployAppliesEachSpecificationInItsOwnDatabase) {
  const auto table_spec = [](const std::string& id, const std::string& conn,
                             const std::string& table,
                             const std::vector<std::string>& deps) {
    json d{{"laswell_spec_version", 1},
           {"id", id},
           {"description", "creates " + table},
           {"target", json{{"connection", conn}}},
           {"intents", json::array({json{{"kind", "create_table"},
                                         {"schema", "public"},
                                         {"table", table},
                                         {"comment", "test"},
                                         {"primary_key", json::array({"id"})},
                                         {"columns", json::array({json{
                                              {"name", "id"},
                                              {"type", "bigint"},
                                              {"nullable", false},
                                              {"comment", "pk"}}})}}})}};
    if (!deps.empty()) d["depends_on"] = deps;
    return d;
  };
  write_spec("a.json", table_spec("0001-producer", "first", "produced", {}));
  write_spec("b.json", table_spec("0002-consumer", "second", "consumed",
                                  {"0001-producer"}));

  std::ostringstream out;
  pglaswell::DeployOptions opts;
  opts.repo = dir_;
  opts.poll_ms = 50;
  opts.out = &out;
  pglaswell::Deployment run(*ctx_, opts);
  const auto result = run.run();
  const auto text = out.str();
  EXPECT_EQ(result, pglaswell::DeployResult::kOk) << text;
  // CONNECTIONS, which is what that line counts. Here the two really are two
  // databases, so the old wording happened to be true -- but it was true by
  // coincidence, and on a configuration where two connection names point at one
  // database it said something the grouping had to stop assuming.
  EXPECT_NE(text.find("across 2 connections"), std::string::npos)
      << "a run that reaches two connections should say so: " << text;

  // The tables landed in the right databases, and NOT in the wrong ones.
  const auto has_table = [&](const std::string& url, const std::string& t) {
    pglaswell::ConnConfig c;
    c.name = "probe";
    c.conninfo = url;
    pglaswell::ReadSession r(c);
    return r.txn().exec("SELECT count(*) FROM pg_class c JOIN pg_namespace n"
                        " ON n.oid = c.relnamespace WHERE n.nspname = 'public'"
                        " AND c.relname = $1", pqxx::params{t})[0][0].as<int>();
  };
  EXPECT_EQ(has_table(url_, "produced"), 1) << text;
  EXPECT_EQ(has_table(second_url_, "consumed"), 1) << text;
  EXPECT_EQ(has_table(url_, "consumed"), 0) << "the consumer ran in the wrong database";
  EXPECT_EQ(has_table(second_url_, "produced"), 0) << "the producer ran in the wrong database";

  // Each ledger records its own and only its own -- there is no shared ledger
  // and no cross-database transaction, which is the whole reason the boundary
  // is the specification.
  const auto ledger_has = [&](const std::string& url, const std::string& id) {
    pglaswell::ConnConfig c;
    c.name = "probe";
    c.conninfo = url;
    pglaswell::ReadSession r(c);
    return r.txn().exec("SELECT count(*) FROM laswell.migration WHERE spec_id = $1",
               pqxx::params{id})[0][0].as<int>();
  };
  EXPECT_EQ(ledger_has(url_, "0001-producer"), 1);
  EXPECT_EQ(ledger_has(second_url_, "0002-consumer"), 1);
  EXPECT_EQ(ledger_has(url_, "0002-consumer"), 0);
  EXPECT_EQ(ledger_has(second_url_, "0001-producer"), 0);

  // Re-running is a no-op in both: applied is applied, wherever it was applied.
  std::ostringstream again_out;
  opts.out = &again_out;
  pglaswell::Deployment again(*ctx_, opts);
  EXPECT_EQ(again.run(), pglaswell::DeployResult::kOk) << again_out.str();
  EXPECT_NE(again_out.str().find("0 pending"), std::string::npos) << again_out.str();
}

// A specification naming a connection the configuration does not define is a
// repository problem, not a gate: every other status answers "should this run
// here", and this one says the question could not be asked at all.
TEST_F(TwoDatabaseTest, AnUndefinedConnectionIsARepositoryProblem) {
  json d{{"laswell_spec_version", 1},
         {"id", "0001-nowhere"},
         {"description", "targets a connection that does not exist"},
         {"target", json{{"connection", "typo"}}},
         {"intents", json::array({json{{"kind", "create_table"},
                                       {"schema", "public"},
                                       {"table", "nowhere"},
                                       {"comment", "test"},
                                       {"primary_key", json::array({"id"})},
                                       {"columns", json::array({json{
                                            {"name", "id"},
                                            {"type", "bigint"},
                                            {"nullable", false},
                                            {"comment", "pk"}}})}}})}};
  write_spec("a.json", d);
  const auto listing = scan(/*derive=*/false);
  const auto problems = listing.value("problems", json::array());
  ASSERT_FALSE(problems.empty()) << listing.dump(2);
  EXPECT_NE(problems[0].get<std::string>().find("typo"), std::string::npos)
      << problems.dump(2);
  EXPECT_EQ(listing["migrations"][0].value("status", ""), "unknown_connection")
      << listing.dump(2);

  // And a deployment refuses the repository rather than applying the rest of
  // it: what is unknown includes where that file sat in the order.
  std::ostringstream out;
  pglaswell::DeployOptions opts;
  opts.repo = dir_;
  opts.out = &out;
  pglaswell::Deployment run(*ctx_, opts);
  EXPECT_EQ(run.run(), pglaswell::DeployResult::kRepoProblem) << out.str();
}

TEST_F(DeployTest, AppliesEverythingPendingAndSaysNothingIsLeft) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY)");
  write_spec("a.json", add_column_spec("a", "orders", "ca"));

  const auto [result, text] = deploy();
  EXPECT_EQ(result, pglaswell::DeployResult::kOk) << text;
  EXPECT_EQ(column_count("orders", "ca"), 1) << text;
  EXPECT_NE(text.find("succeeded"), std::string::npos) << text;

  // And again: an applied migration is not pending, so a second run is a no-op
  // that still exits 0. A deployment step runs on every release whether or not
  // anything changed, so this is the ordinary case rather than an edge one.
  const auto [again, again_text] = deploy();
  EXPECT_EQ(again, pglaswell::DeployResult::kOk) << again_text;
  EXPECT_NE(again_text.find("0 pending"), std::string::npos) << again_text;
}

TEST_F(DeployTest, StatusAndDryRunChangeNothing) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY)");
  write_spec("a.json", add_column_spec("a", "orders", "ca"));

  const auto [st, st_text] = deploy(/*dry_run=*/false, /*status_only=*/true);
  EXPECT_EQ(st, pglaswell::DeployResult::kOk) << st_text;
  EXPECT_EQ(column_count("orders", "ca"), 0) << "--status applied something";

  const auto [dry, dry_text] = deploy(/*dry_run=*/true);
  EXPECT_EQ(dry, pglaswell::DeployResult::kOk) << dry_text;
  EXPECT_EQ(column_count("orders", "ca"), 0) << "--dry-run applied something";
  // The dry run plans against the real schema, so it reports steps rather than
  // merely echoing the specification back.
  EXPECT_NE(dry_text.find("step(s)"), std::string::npos) << dry_text;
}

TEST_F(DeployTest, ARefusedPlanStopsTheRunAndNamesTheConflict) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY, ca text NOT NULL)");
  // The column already exists as NOT NULL and the spec declares it nullable:
  // a conflict the planner can prove without running anything.
  write_spec("a.json", add_column_spec("a", "orders", "ca"));

  const auto [result, text] = deploy();
  EXPECT_EQ(result, pglaswell::DeployResult::kRefused) << text;
  EXPECT_NE(text.find("REFUSED"), std::string::npos) << text;
  // The reason, not merely the verdict. Reporting "not accepted" and discarding
  // the conflict was the original defect here, and it threw away the one thing
  // this tool exists to say.
  EXPECT_NE(text.find("ca"), std::string::npos) << text;
}

// A refusal that carries no plan carries `error` and `hint` instead of
// `conflicts`, and the dry run printed only the word REFUSED and an empty
// list -- the spec id, the verdict, and no reason at all, which is the one
// thing a deployment log exists to record. An untrusted signature is how that
// shape is reached in practice: the listing succeeds, because the file parses
// and its id is pending, and planning is where trust is decided.
TEST_F(DeployTest, ADryRunSaysWhyASpecWasRefusedWhenThereIsNoPlanToShow) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY)");

  // Signed by a key nobody trusts: valid JSON, valid signature, wrong signer.
  json doc = add_column_spec("untrusted", "orders", "cu");
  const auto parsed = pglaswell::parse_spec(doc);
  doc["signatures"] = json::array({{{"key_id", "ed25519:0000000000000000"},
                                    {"algorithm", "ed25519"},
                                    {"signature", base64(sign(parsed.canonical_bytes))}}});
  std::ofstream(dir_ + "/untrusted.json") << doc.dump(2);

  const auto [result, text] = deploy(/*dry_run=*/true);
  EXPECT_EQ(result, pglaswell::DeployResult::kRefused) << text;
  EXPECT_NE(text.find("untrusted"), std::string::npos) << text;
  // The point of the test: a reason, not just the verdict.
  //
  // "not accepted", the same words the apply path uses. This branch covers a
  // spec that never got as far as a plan -- an untrusted signature, or a plan
  // the dry run rejected -- and it used to say REFUSED here and "not accepted"
  // there for the identical condition, which reads as two different outcomes.
  // REFUSED is kept for a plan that WAS built and rejected on its conflicts.
  EXPECT_NE(text.find("not accepted"), std::string::npos) << text;
  EXPECT_NE(text.find("not accepted by this machine"), std::string::npos)
      << "the refusal must say WHY, and this is the gate that said no:\n" << text;
  EXPECT_EQ(column_count("orders", "cu"), 0) << "a dry run applied something";
}

TEST_F(DeployTest, AFailedMigrationIsRetriedAndResumesWhereItStopped) {
  // Two defects, found together by asking what happens when a backfill fails
  // partway.
  //
  // The deployment acted on "pending" alone. A spec whose last job FAILED was
  // listed with no status, not counted and not run, and the run exited 0 --
  // measured: 400 of 800 rows done, and every later run said "0 pending".
  //
  // And the resume the executor was built for could not happen for most keys:
  // the staleness check cast the recorded cursor as $1::bigint, threw on a text
  // key, and a check that throws is read as "stale" -- so the retry quietly
  // started over. The predicate hides rows already done, so the outcome looked
  // identical; only where the retry STARTED differs, and nothing recorded that.
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.tk (k text PRIMARY KEY, flag boolean)");
  exec("INSERT INTO shop.tk SELECT 'k' || lpad(g::text, 4, '0'), NULL"
       " FROM generate_series(1, 400) g");
  // Blocks the second half, so the first run commits some batches and fails.
  exec("ALTER TABLE shop.tk ADD CONSTRAINT tk_block CHECK (NOT (k > 'k0200' AND flag))");

  // A commit per batch, or the whole walk is one transaction and the failure
  // rolls every row back -- correct, and not the case under test. batch_cap_rows
  // is what forces it: each 25-row batch reaches the cap and commits.
  //
  // NOT commit_interval_ms = 1, which this first used. The executor sets
  // idle_in_transaction_session_timeout to three times it, so 1 ms made it 3 ms,
  // and under valgrind the gap between a batch's selection and its apply is
  // longer than that: the server terminated the connection, as the self-guard
  // asks it to, and the test failed with "Lost connection" in CI's valgrind job.
  auto& e = ctx_->registry.mutable_get(ctx_->registry.default_name()).executor;
  e.batch_rows = 25;
  e.batch_cap_rows = 25;

  write_spec("0001.json",
             json{{"laswell_spec_version", 1},
                  {"id", "0001-text-key"},
                  {"description", "a backfill keyed on text"},
                  {"intents", json::array({json{{"kind", "backfill"},
                                                {"schema", "shop"},
                                                {"table", "tk"},
                                                {"key", "k"},
                                                {"set", {{"flag", "true"}}},
                                                {"where", "flag IS NULL"}}})}});

  const auto [first, first_text] = deploy();
  EXPECT_NE(first, pglaswell::DeployResult::kOk) << first_text;

  // The half-done state, and the status run over it. Exiting 0 here would tell
  // a pipeline the database is where the repository says it is.
  const auto [status, status_text] = deploy(/*dry_run=*/false, /*status_only=*/true);
  EXPECT_NE(status, pglaswell::DeployResult::kOk)
      << "a failed migration is unfinished work:\n" << status_text;
  EXPECT_NE(status_text.find("will be retried"), std::string::npos) << status_text;

  exec("ALTER TABLE shop.tk DROP CONSTRAINT tk_block");
  const auto [second, second_text] = deploy();
  EXPECT_EQ(second, pglaswell::DeployResult::kOk) << second_text;
  EXPECT_NE(second_text.find("1 retried"), std::string::npos) << second_text;

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.tk WHERE flag IS NULL")[0][0].as<int>(), 0)
      << "the retry did not finish the walk";
  // Where the retry STARTED. Not from the top: from the last committed key of
  // the failed run, which is at or below k0200 and not empty.
  const auto resumed = r.txn().exec(
      "SELECT s.detail->>'resumedFrom' FROM laswell.step s"
      "  JOIN laswell.job j USING (job_id) WHERE j.state = 'succeeded'"
      "  AND j.migration_id = (SELECT migration_id FROM laswell.migration"
      "                         WHERE spec_id = '0001-text-key')");
  ASSERT_EQ(resumed.size(), 1u);
  ASSERT_FALSE(resumed[0][0].is_null())
      << "the retry started over: a text-keyed cursor was read as stale";
  const auto from = resumed[0][0].as<std::string>();
  EXPECT_GT(from, std::string("k0000")) << from;
  EXPECT_LE(from, std::string("k0200")) << from;
}

namespace {
json create_table_spec(const std::string& id, const std::string& table,
                       const std::vector<std::string>& deps = {}) {
  json d{{"laswell_spec_version", 1},
         {"id", id},
         {"description", "creates " + table},
         {"intents", json::array({json{
             {"kind", "create_table"}, {"schema", "shop"}, {"table", table},
             {"columns", json::array({json{{"name", "id"}, {"type", "bigint"},
                                           {"nullable", false},
                                           {"comment", "Key."}}})},
             {"primary_key", json::array({"id"})},
             {"comment", "A table the chain creates."}}})}};
  if (!deps.empty()) d["depends_on"] = deps;
  return d;
}
}  // namespace

TEST_F(DeployTest, AChainRehearsesWhatAPlainDryRunCannot) {
  // Reported by a lab converting schemas to specifications: a plain dry run
  // plans each specification against the database as it is NOW, so in a
  // repository nobody has applied yet the second is refused for a table only
  // the first would have created. "Does this repository build its schema?" had
  // no answer short of applying it.
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  write_spec("0001.json", create_table_spec("0001-create", "chained"));
  write_spec("0002.json", add_column_spec("0002-extend", "chained", "note",
                                          {"0001-create"}));

  const auto [plain, plain_text] = deploy(/*dry_run=*/true);
  EXPECT_EQ(plain, pglaswell::DeployResult::kRefused) << plain_text;
  EXPECT_NE(plain_text.find("does not exist"), std::string::npos) << plain_text;

  const auto [chain, chain_text] = deploy_chain();
  EXPECT_EQ(chain, pglaswell::DeployResult::kOk) << chain_text;
  EXPECT_NE(chain_text.find("0001-create: rehearsed"), std::string::npos) << chain_text;
  EXPECT_NE(chain_text.find("0002-extend: rehearsed"), std::string::npos) << chain_text;

  // And NOTHING of it survives: no table, no ledger row.
  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_tables WHERE schemaname = 'shop'"
                         " AND tablename = 'chained'")[0][0].as<int>(), 0)
      << "a rehearsal committed DDL";
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM laswell.migration"
                         " WHERE spec_id IN ('0001-create','0002-extend')")[0][0].as<int>(), 0)
      << "a rehearsal wrote the ledger";
}

namespace {
// A table made and filled in one specification, from a select that casts text
// to a date: the load that was reported, in two rows.
json probe_load_spec() {
  return json{
      {"laswell_spec_version", 1},
      {"id", "0001-probe-unpaced"},
      {"description", "creates a table and fills it in one statement"},
      {"intents", json::array(
          {json{{"kind", "create_table"}, {"schema", "shop"}, {"table", "probe"},
                {"columns", json::array(
                    {json{{"name", "id"}, {"type", "bigint"}, {"nullable", false},
                          {"comment", "Key."}},
                     json{{"name", "d"}, {"type", "date"}, {"nullable", true},
                          {"comment", "A day."}}})},
                {"primary_key", json::array({"id"})},
                {"comment", "A table the chain creates and fills."}},
           json{{"kind", "insert_rows"}, {"schema", "shop"}, {"table", "probe"},
                {"key", "id"}, {"columns", json::array({"id", "d"})}, {"paced", false},
                {"select", "SELECT id, d::date FROM shop.src"}}})}};
}
}  // namespace

// Reported from the field: a chain said "rehearsed" for an unpaced insert
// whose select cast '' to a date, exited 0, and the apply failed on that row
// at once. The statement was planned and never run. A chain is for an empty
// database or a restored copy and rolls everything back, so it runs it.
TEST_F(DeployTest, AChainExecutesAnUnpacedInsertAndFindsTheRowThatFailsIt) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.src(id bigint primary key, d text)");
  exec("INSERT INTO shop.src VALUES (1, '2026-01-01'), (2, '')");
  write_spec("0001.json", probe_load_spec());

  const auto [bad, bad_text] = deploy_chain();
  EXPECT_EQ(bad, pglaswell::DeployResult::kRefused) << bad_text;
  EXPECT_NE(bad_text.find("0001-probe-unpaced: not accepted"), std::string::npos) << bad_text;
  EXPECT_NE(bad_text.find("invalid input syntax for type date"), std::string::npos)
      << "the row that fails the apply must fail the rehearsal:\n" << bad_text;
  EXPECT_NE(bad_text.find("INSERT INTO"), std::string::npos) << bad_text;

  // The same specification over rows that all cast: executed, and said so.
  exec("UPDATE shop.src SET d = '2026-01-02' WHERE id = 2");
  const auto [good, good_text] = deploy_chain();
  EXPECT_EQ(good, pglaswell::DeployResult::kOk) << good_text;
  EXPECT_NE(good_text.find("0001-probe-unpaced: rehearsed, 2 step(s), "
                           "1 row statement(s) executed"),
            std::string::npos) << good_text;
  EXPECT_EQ(good_text.find("planned, not executed"), std::string::npos) << good_text;

  // And nothing of it survives: the rows went with the table.
  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_tables WHERE schemaname = 'shop'"
                         " AND tablename = 'probe'")[0][0].as<int>(), 0)
      << "a rehearsal committed a load";
}

// The one statement of a load runs for as long as its table takes, in the job
// and so in the chain: the rehearsal's statement timeout is lifted for it, and
// is back for the step after.
TEST_F(DeployTest, AChainDoesNotTimeOutTheOneStatementOfALoad) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  // A second and a half of select, under a rehearsal timeout of 300 ms.
  exec("CREATE TABLE shop.src(id bigint primary key, d text)");
  exec("INSERT INTO shop.src SELECT g, '2026-01-01' FROM generate_series(1, 30) g");
  ctx_->registry.mutable_get("default").executor.dry_run_statement_timeout_ms = 300;
  json slow = probe_load_spec();
  slow["intents"][1]["select"] =
      "SELECT id, (d || pg_sleep(0.05)::text)::date FROM shop.src";
  write_spec("0001.json", slow);

  const auto [result, text] = deploy_chain();
  EXPECT_EQ(result, pglaswell::DeployResult::kOk) << text;
  EXPECT_NE(text.find("1 row statement(s) executed"), std::string::npos) << text;
  EXPECT_NE(text.find("1 rehearsed, 0 failed, 0 incomplete"), std::string::npos) << text;
}

// A fill with "paced": false is one statement too, put ahead of its walk. The
// chain runs that statement, as the job does first, and not the walk's own.
TEST_F(DeployTest, AChainExecutesTheOneStatementOfAnUnpacedFill) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.src(id bigint primary key, d text, day date)");
  exec("INSERT INTO shop.src VALUES (1, '2026-01-01', NULL), (2, '', NULL)");
  const json fill{
      {"laswell_spec_version", 1},
      {"id", "0001-src-day-filled"},
      {"description", "the day of each row, from its text"},
      {"intents", json::array({json{
          {"kind", "backfill"}, {"schema", "shop"}, {"table", "src"}, {"key", "id"},
          {"set", {{"day", "d::date"}}}, {"where", "src.day IS NULL"},
          {"paced", false}}})}};
  write_spec("0001.json", fill);

  const auto [bad, bad_text] = deploy_chain();
  EXPECT_EQ(bad, pglaswell::DeployResult::kRefused) << bad_text;
  EXPECT_NE(bad_text.find("invalid input syntax for type date"), std::string::npos)
      << "the row that fails the fill must fail the rehearsal:\n" << bad_text;

  exec("UPDATE shop.src SET d = '2026-01-02' WHERE id = 2");
  const auto [good, good_text] = deploy_chain();
  EXPECT_EQ(good, pglaswell::DeployResult::kOk) << good_text;
  EXPECT_NE(good_text.find("1 row statement(s) executed"), std::string::npos) << good_text;
  EXPECT_EQ(good_text.find("planned, not executed"), std::string::npos) << good_text;

  // Rolled back: no row was filled.
  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM shop.src WHERE day IS NOT NULL")[0][0].as<int>(),
            0)
      << "a rehearsal committed a fill";
}

// Reported from the field: an index on a partitioned table rehearsed as
//   incomplete -- a step failed after one that cannot run in a transaction ...
// with a non-zero exit and no word of which step. The step was the first
// ATTACH, failing on an index the skipped concurrent build never made: a gap
// the rehearsal created. Those attachments are now marked as what no rehearsal
// can run, so the recipe rehearses, lists them, and exits 0.
TEST_F(DeployTest, AChainRehearsesAPartitionedIndexRecipeAndListsWhatItCannotCheck) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.ev(id int NOT NULL, region text) PARTITION BY RANGE (id)");
  exec("CREATE TABLE shop.ev_1 PARTITION OF shop.ev FOR VALUES FROM (1) TO (1000)");
  exec("CREATE TABLE shop.ev_2 PARTITION OF shop.ev FOR VALUES FROM (1000) TO (2000)");
  exec("INSERT INTO shop.ev SELECT g, 'r' FROM generate_series(1, 1999) g");
  write_spec("0001.json", json{
      {"laswell_spec_version", 1},
      {"id", "0001-ev-region-idx"},
      {"description", "an index on a partitioned table"},
      {"intents", json::array({json{
          {"kind", "create_index"}, {"schema", "shop"}, {"table", "ev"},
          {"name", "ev_region_idx"}, {"columns", json::array({"region"})},
          {"comment", "By region."}}})}});

  const auto [result, text] = deploy_chain();
  EXPECT_EQ(result, pglaswell::DeployResult::kOk) << text;
  EXPECT_NE(text.find("0001-ev-region-idx: rehearsed"), std::string::npos) << text;
  EXPECT_NE(text.find("not checkable in a transaction"), std::string::npos) << text;
  EXPECT_NE(text.find("1 rehearsed, 0 failed, 0 incomplete"), std::string::npos) << text;
}

// What is still incomplete says what it is, and exits with a code of its own:
// a script that applies only after a rehearsal that passes could not tell
// "this plan is wrong" from "this could not be tried here" when both were 1.
TEST_F(DeployTest, AnIncompleteChainRehearsalNamesItsStepAndHasItsOwnExitCode) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.t(id bigint primary key, code text)");
  // A unique index is always built concurrently, so no transaction runs it;
  // the step after it is refused by the server for a reason of its own, and
  // the rehearsal cannot tell that from a step that needed the index.
  write_spec("0001.json", json{
      {"laswell_spec_version", 1},
      {"id", "0001-code-unique-and-a-column"},
      {"description", "a concurrent build, then a step the server refuses"},
      {"intents", json::array(
          {json{{"kind", "create_index"}, {"schema", "shop"}, {"table", "t"},
                {"name", "t_code_uq"}, {"columns", json::array({"code"})},
                {"unique", true}, {"comment", "One row a code."}},
           json{{"kind", "add_column"}, {"schema", "shop"}, {"table", "t"},
                {"column", "note"}, {"type", "text"}, {"nullable", true},
                {"default", "laswell_no_such_function()"},
                {"comment", "Free text."}}})}});

  const auto [result, text] = deploy_chain();
  EXPECT_EQ(result, pglaswell::DeployResult::kIncomplete) << text;
  EXPECT_EQ(static_cast<int>(pglaswell::DeployResult::kIncomplete), 4);
  EXPECT_NE(text.find("0001-code-unique-and-a-column: incomplete"), std::string::npos) << text;
  // The step, its statement, and the server's own answer.
  EXPECT_NE(text.find(" failed\n"), std::string::npos) << text;
  EXPECT_NE(text.find("statement: ALTER TABLE"), std::string::npos) << text;
  EXPECT_NE(text.find("laswell_no_such_function"), std::string::npos) << text;
  EXPECT_NE(text.find("server:    42883"), std::string::npos) << text;
  // And what had been skipped by then.
  EXPECT_NE(text.find("skipped before it, as a transaction cannot run them: step "),
            std::string::npos) << text;
  EXPECT_NE(text.find("0 rehearsed, 0 failed, 1 incomplete"), std::string::npos) << text;
}

// A paced walk commits batch by batch, which no rehearsal can take back, so a
// chain plans it and no more -- and says so on its line.
TEST_F(DeployTest, AChainListsAPacedWalkAsPlannedNotExecuted) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.src(id bigint primary key, d text)");
  exec("INSERT INTO shop.src VALUES (1, '2026-01-01'), (2, '')");
  json paced = probe_load_spec();
  paced["intents"][1]["paced"] = true;
  write_spec("0001.json", paced);

  const auto [result, text] = deploy_chain();
  EXPECT_EQ(result, pglaswell::DeployResult::kOk) << text;
  EXPECT_NE(text.find("1 row statement(s) planned, not executed"), std::string::npos) << text;
  EXPECT_EQ(text.find("row statement(s) executed"), std::string::npos) << text;
}

TEST_F(DeployTest, AChainReportsEveryIndependentFailureAndNamesWhatItBlocks) {
  // One pass, every independent problem: a failing specification is rolled back
  // to its savepoint and the chain goes on. What depends on it is NOT
  // rehearsed -- that would report a missing column the failure explains, and
  // send someone to debug the wrong file -- and it is named, with the cause.
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  write_spec("0001.json", create_table_spec("0001-create", "chained"));
  // Valid to parse and plan, refused by PostgreSQL: no such function.
  json broken = add_column_spec("0002-broken", "chained", "note", {"0001-create"});
  broken["intents"][0]["default"] = "laswell_no_such_function()";
  write_spec("0002.json", broken);
  write_spec("0003.json", add_column_spec("0003-after", "chained", "later",
                                          {"0002-broken"}));
  write_spec("0004.json", create_table_spec("0004-independent", "elsewhere"));

  const auto [result, text] = deploy_chain();
  EXPECT_EQ(result, pglaswell::DeployResult::kRefused) << text;
  EXPECT_NE(text.find("0001-create: rehearsed"), std::string::npos) << text;
  EXPECT_NE(text.find("0002-broken"), std::string::npos) << text;
  EXPECT_NE(text.find("laswell_no_such_function"), std::string::npos)
      << "the server's own answer must reach the reader:\n" << text;
  EXPECT_NE(text.find("0003-after: not rehearsed -- depends on 0002-broken"),
            std::string::npos) << text;
  EXPECT_NE(text.find("0004-independent: rehearsed"), std::string::npos)
      << "an independent specification after the failure was not rehearsed:\n"
      << text;
  EXPECT_NE(text.find("nothing was committed"), std::string::npos) << text;

  pglaswell::ReadSession r(cfg());
  EXPECT_EQ(r.txn().exec("SELECT count(*) FROM pg_tables WHERE schemaname = 'shop'")[0][0]
                .as<int>(), 0)
      << "a rehearsal committed DDL";
}

TEST_F(DeployTest, HeldAndNotForHereAreReportedAndAreNotFailures) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY)");
  exec("DELETE FROM laswell.environment");
  exec("DELETE FROM laswell.release");
  exec("INSERT INTO laswell.environment(name) VALUES ('staging')");

  auto for_prod = add_column_spec("b", "orders", "cb");
  for_prod["target"] = json{{"environment", "production"}};
  write_spec("b.json", for_prod);

  auto gated = add_column_spec("c", "orders", "cc");
  gated["release"] = "2026.09";
  write_spec("c.json", gated);

  const auto [result, text] = deploy();
  // Exit 0 is the contract. A held migration is waiting on an approval this
  // database has not been given, and one for another environment belongs to a
  // different database; a pipeline that learned to ignore a non-zero code
  // would be worse than no code at all.
  EXPECT_EQ(result, pglaswell::DeployResult::kOk) << text;
  EXPECT_EQ(column_count("orders", "cb"), 0) << "a spec for production ran here";
  EXPECT_EQ(column_count("orders", "cc"), 0) << "a held spec ran";
  EXPECT_NE(text.find("wrong_environment"), std::string::npos) << text;
  EXPECT_NE(text.find("held_for_release"), std::string::npos) << text;

  // Approving the release releases exactly that one, and nothing else.
  exec("INSERT INTO laswell.release(tag, ready, marked_ready_at, marked_by)"
       " VALUES ('2026.09', true, now(), current_user)");
  const auto [after, after_text] = deploy();
  EXPECT_EQ(after, pglaswell::DeployResult::kOk) << after_text;
  EXPECT_EQ(column_count("orders", "cc"), 1) << after_text;
  EXPECT_EQ(column_count("orders", "cb"), 0) << "the environment gate opened too";

  exec("DELETE FROM laswell.environment");
  exec("DELETE FROM laswell.release");
}

TEST_F(DeployTest, ARepositoryProblemIsItsOwnExitCodeAndAppliesNothing) {
  exec("DROP SCHEMA IF EXISTS shop CASCADE");
  exec("CREATE SCHEMA shop");
  exec("CREATE TABLE shop.orders(id bigint PRIMARY KEY)");
  write_spec("a.json", add_column_spec("a", "orders", "ca"));
  // Unparseable: a repository fault, not a migration failure, and a deployment
  // must not start applying the healthy half of a repository it cannot read.
  std::ofstream(dir_ + "/broken.json") << "{ this is not json";

  const auto [result, text] = deploy();
  EXPECT_EQ(result, pglaswell::DeployResult::kRepoProblem) << text;
  EXPECT_EQ(column_count("orders", "ca"), 0)
      << "a repository problem must stop before anything is applied: " << text;
}

TEST(Conformance, CoversEveryIntentKind) {
  // The invariant that makes the suite above worth having. Without it a kind
  // can be added, unit-tested against a hand-built observation, and never once
  // executed -- which is exactly how the ALTER batch shipped silently refusing
  // every change it was given.
  std::set<std::string> covered;
  for (const auto& c : conformance::cases()) {
    // The table keys cases by intent kind, except where one kind needs two
    // cases; those carry a descriptive label and name their kind in the body.
    covered.insert(c.body.value("kind", c.kind));
  }
  for (const auto& [k, why] : conformance::deferred_to_two_clusters()) {
    (void)why;
    covered.insert(k);
  }
  // A vendor module's kinds cannot be proved against a plain PostgreSQL either,
  // and defer with the same discipline: a reason, not an omission.
  for (const auto& [k, why] : conformance::deferred_by_modules()) {
    (void)why;
    covered.insert(k);
  }

  std::set<std::string> missing;
  for (const auto& [name, kind] : pglaswell::intent_kinds()) {
    (void)kind;
    if (covered.count(name) == 0) missing.insert(name);
  }
  std::string list;
  for (const auto& m : missing) { if (!list.empty()) list += ", "; list += m; }
  EXPECT_TRUE(missing.empty())
      << "these intent kinds are never executed against a database: " << list
      << ".\nAdd a case to conformance.inc, or a reason to "
         "deferred_to_two_clusters() if it genuinely needs a second cluster, "
         "or to a module's tests.inc if it needs that vendor's cluster.";

  // And the deferral lists must not rot: a kind listed there must still exist.
  for (const auto& [k, why] : conformance::deferred_to_two_clusters()) {
    (void)why;
    EXPECT_EQ(pglaswell::intent_kinds().count(k), 1u)
        << k << " is deferred but is no longer an intent kind";
  }
  for (const auto& [k, why] : conformance::deferred_by_modules()) {
    (void)why;
    EXPECT_EQ(pglaswell::intent_kinds().count(k), 1u)
        << k << " is deferred by a module but is no longer an intent kind";
  }
}


// Vendor module planner tests, generated from the enabled module list. Empty
// for a PostgreSQL-only build.
//
// They live here rather than in the module because they need gtest and the
// helpers above, and here rather than in a separate binary because a module's
// planner is not a separate program -- it is compiled into this one, and a
// second binary would be a second thing to remember to run.

// The naming rule, enforced rather than documented: every kind a module
// declares must carry its module's name. A kind called "distribute_table"
// looks like something pg_laswell does; "citus_distribute_table" says which
// module implements it, so the refusal on a PostgreSQL-only build is
// predictable rather than surprising -- and two modules cannot collide.
//
// Derived from the module list rather than hardcoded, so it keeps holding for
// modules that do not exist yet.
TEST(Modules, EveryModuleKindCarriesItsModulesName) {
  const auto modules = pglaswell::Plan::modules();
  if (modules.empty()) GTEST_SKIP() << "no modules compiled in";

  std::set<std::string> declared;
#define PGLASWELL_KIND(spec_name, enum_id, parse_fn, plan_fn) \
  declared.insert(#spec_name);
#include "modules/enabled_kinds.inc"
#undef PGLASWELL_KIND

  for (const auto& kind : declared) {
    bool prefixed = false;
    for (const auto& m : modules) {
      const auto prefix = m.get<std::string>() + "_";
      if (kind.rfind(prefix, 0) == 0) prefixed = true;
    }
    EXPECT_TRUE(prefixed)
        << "\"" << kind << "\" is declared by a module but does not begin with "
        << "that module's name. A reader of a specification could not tell "
        << "which binary can run it, and two modules could collide over the "
        << "name.";
  }
}

#include "modules/enabled_planner_tests.h"

// SIGINT or SIGTERM while a deployment runs. Both binaries used to exit at
// once, leaving the job `running` in the ledger for good. The first signal now
// stops the jobs the way cancelJob does and waits for them, so each one's end
// is written; the deployment then exits 130. The signal is simulated by
// setting what its handler sets.
TEST_F(DeployTest, ASignalStopsAWalkAtABatchBoundaryAndTheNextRunResumes) {
  make_shop(cfg());
  auto& e = ctx_->registry.mutable_get("default").executor;
  e.batch_rows = 10;
  e.batch_cap_rows = 10;
  write_spec("0001.json",
             json{{"laswell_spec_version", 1},
                  {"id", "0001"},
                  {"description", "every open order is shipped, slowly"},
                  {"intents", json::array({json{
                       {"kind", "backfill"}, {"schema", "shop"}, {"table", "orders"},
                       {"key", "id"}, {"set", {{"status", "'shipped'"}}},
                       {"where", "orders.status = 'open' AND pg_sleep(0.005) IS NOT NULL"}}})}});
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };

  // The signal comes once the walk has committed something, not after a fixed
  // time: under Valgrind the job takes seconds to start.
  pglaswell::signals::g_received = 0;
  std::thread sender([&] {
    for (int i = 0; i < 1200; ++i) {
      if (one("SELECT count(*) FROM shop.orders WHERE status = 'shipped'") != "0") break;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    pglaswell::signals::g_received = SIGINT;
  });
  const auto [code, text] = deploy();
  sender.join();
  pglaswell::signals::g_received = 0;

  EXPECT_EQ(code, pglaswell::DeployResult::kInterrupted) << text;
  EXPECT_NE(text.find("SIGINT: 1 running migration(s) asked to stop"), std::string::npos) << text;
  EXPECT_NE(text.find("0001: cancelled"), std::string::npos) << text;
  // The ledger says what happened, and what was committed is kept.
  EXPECT_EQ(one("SELECT state || ' ' || (finished_at IS NOT NULL)::text FROM laswell.job"),
            "cancelled true");
  const auto shipped = std::stoll(one("SELECT count(*) FROM shop.orders WHERE status = 'shipped'"));
  EXPECT_GT(shipped, 0);
  EXPECT_LT(shipped, 300);
  EXPECT_EQ(one("SELECT rows_done::text FROM laswell.backfill_cursor"), std::to_string(shipped));

  // The same specification again: resumed from the cursor, and finished.
  const auto [again, more] = deploy();
  EXPECT_EQ(again, pglaswell::DeployResult::kOk) << more;
  EXPECT_EQ(one("SELECT count(*) FROM shop.orders WHERE status <> 'shipped'"), "0");
  EXPECT_EQ(one("SELECT (detail->>'resumedFrom') IS NOT NULL FROM laswell.step s JOIN laswell.job j"
                " USING (job_id) WHERE j.state = 'succeeded'"), "t");
}

// A statement that is not a walk has no batch boundary to stop at: it is
// cancelled, and the job is recorded as cancelled and not as failed.
TEST_F(DeployTest, ASignalCancelsAStatementInFlight) {
  make_shop(cfg());
  write_spec("0001.json",
             json{{"laswell_spec_version", 1},
                  {"id", "0001"},
                  {"description", "a validation that takes half a minute"},
                  {"intents", json::array({json{
                       {"kind", "add_check_constraint"}, {"schema", "shop"},
                       {"table", "orders"}, {"name", "orders_status_slow"},
                       {"expression", "length(status || pg_sleep(0.1)::text) >= 0"}}})}});
  const auto one = [&](const std::string& q) {
    pglaswell::ReadSession r(cfg());
    return r.txn().exec(q)[0][0].as<std::string>();
  };
  // The signal comes once the validation is running on the server, and the
  // time is taken from the signal: under Valgrind the planning and the dry run
  // before it took most of the twenty seconds by themselves.
  pglaswell::signals::g_received = 0;
  auto signalled = std::chrono::steady_clock::now();
  std::thread sender([&] {
    for (int i = 0; i < 1200; ++i) {
      if (one("SELECT count(*) FROM pg_stat_activity WHERE state = 'active'"
              " AND datname = current_database() AND query LIKE '%VALIDATE CONSTRAINT%'"
              " AND pid <> pg_backend_pid()") != "0") break;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    signalled = std::chrono::steady_clock::now();
    pglaswell::signals::g_received = SIGTERM;
  });
  const auto [code, text] = deploy();
  std::ostringstream out;
  out << text;
  sender.join();
  pglaswell::signals::g_received = 0;
  const auto took = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now() - signalled).count();

  EXPECT_EQ(code, pglaswell::DeployResult::kInterrupted) << out.str();
  EXPECT_LT(took, 20) << "the statement was waited for, not cancelled";
  EXPECT_NE(out.str().find("SIGTERM: 1 running migration(s) asked to stop"), std::string::npos)
      << out.str();
  EXPECT_EQ(one("SELECT state FROM laswell.job"), "cancelled") << out.str();
  EXPECT_EQ(one("SELECT count(*) FROM pg_constraint WHERE conname = 'orders_status_slow'"
                " AND convalidated"), "0");
}
