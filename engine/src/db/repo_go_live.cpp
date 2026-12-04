#include "db/repo_go_live.hpp"

#include "core/log.hpp"
#include "db/database.hpp"
#include "db/repo_knowledge.hpp"
#include "db/repo_settings.hpp"
#include "jobs/queue.hpp"

#include <boost/json/serialize.hpp>
#include <boost/json/value_from.hpp>

#include <algorithm>
#include <format>

namespace poni::repo {

using db::iso;
using db::to_timestamptz;

namespace {

using OptString = std::optional<std::string>;
using OptId = std::optional<std::int64_t>;

// The judge thinks before it answers, so its limit is not the writer's.
constexpr std::int64_t kJudgeMaxTokens = 8000;
constexpr int kCaseJobAttempts = 3;

audit::Actor tester() { return audit::Actor::system("go-live"); }

// A test's row does not hold its cases: get_go_live_test adds them, and the tests a start returns leave them out.
const db::FilledLater kCases{"cases"};

// The columns of a model::GoLiveTest.
std::string test_select() {
    return std::format(R"sql(
        SELECT g.id, g.location_id, l.title AS location_title, g.fingerprint, g.status, g.summary, g.auto_reply_min_stars, g.corpus_version,
               -- Is the corpus the test used the one its location's industry has now?
               coalesce(g.corpus_version = (SELECT i.corpus_version FROM kb_industries i WHERE i.key = l.industry_key), false)
                   AS corpus_current,
               g.kb_version, g.repeats, g.real_reviews,
               (SELECT count(*) FROM go_live_cases k WHERE k.test_id = g.id) AS cases_total,
               (SELECT count(*) FROM go_live_cases k WHERE k.test_id = g.id AND k.verdict <> 'pending') AS cases_done,
               (SELECT count(*) FROM llm_calls c WHERE c.go_live_test_id = g.id) AS model_calls,
               (SELECT sum(c.estimated_cost_usd)::float8 FROM llm_calls c WHERE c.go_live_test_id = g.id) AS spent_usd,
               (SELECT u.email FROM users u WHERE u.id = g.started_by) AS started_by, {} AS started_at, {} AS finished_at
          FROM go_live_tests g JOIN locations l ON l.id = g.location_id)sql",
                       iso("g.started_at"), iso("g.finished_at"));
}

std::optional<model::GoLiveTest> test_without_cases(pqxx::transaction_base& tx, std::int64_t test_id) {
    return db::row_as<model::GoLiveTest>(tx, test_select() + " WHERE g.id = $1", pqxx::params{test_id}, kCases);
}

// ---- the cases of a test -----------------------------------------------------------------

struct RealReview {
    std::int64_t id = 0;
    int stars = 0;
};

// The location's own recent praise (D-075): its newest 4 and 5 star reviews
// with text. One without text never auto replies (D-110), so it tests nothing.
std::vector<RealReview> real_reviews(pqxx::transaction_base& tx, std::int64_t location_id) {
    std::vector<RealReview> out;
    const auto rows = tx.exec("SELECT r.id, r.rating FROM reviews r "
                              "WHERE r.location_id = $1 AND r.rating >= 4 "
                              "AND r.removed_at IS NULL AND r.ignored_at IS NULL AND btrim(coalesce(r.original_text, '')) <> '' "
                              "ORDER BY r.google_created_at DESC, r.id DESC LIMIT $2",
                              pqxx::params{location_id, kGoLiveRealWithText});
    for (const auto& row : rows) out.push_back({row[0].as<std::int64_t>(), row[1].as<int>()});
    return out;
}

// Puts up to `count` cases of the test that are not queued yet into the job queue.
void queue_cases(pqxx::transaction_base& tx, std::int64_t test_id, int count, core::TimePoint now) {
    const auto rows = tx.exec("UPDATE go_live_cases SET queued = true WHERE id IN "
                              "(SELECT id FROM go_live_cases WHERE test_id = $1 AND NOT queued ORDER BY id LIMIT $2) RETURNING id",
                              pqxx::params{test_id, count});
    for (const auto& row : rows) {
        const auto case_id = row[0].as<std::int64_t>();
        jobs::sql::enqueue(tx,
                           {.kind = std::string(kGoLiveCaseKind),
                            .payload = boost::json::object{{"case_id", case_id}},
                            .run_at = std::nullopt,
                            .idempotency_key = std::format("case:{}", case_id),
                            .max_attempts = kCaseJobAttempts},
                           now);
    }
}

// The location's row is taken before a test's row by everything that opens
// or ends a test, as start_go_live does: a start holds the location and then
// waits on the running test through the index, so a test ended first and its
// location locked second would wait on the start that waits on it.
// `FOR NO KEY UPDATE`, unlike `repo_settings.cpp`'s `lock_location` (`FOR UPDATE`):
// an insert that names the location takes `FOR KEY SHARE`, which this mode does not block.
void lock_location_no_key(pqxx::transaction_base& tx, std::int64_t location_id) {
    tx.exec("SELECT 1 FROM locations WHERE id = $1 FOR NO KEY UPDATE", pqxx::params{location_id});
}

// Ends a running test, and says whether it did. The engine's own act: only a
// pass opens the gate, and a pass switches nothing on.
bool end_test(pqxx::transaction_base& tx, std::int64_t test_id, std::string_view status, const std::string& summary, core::TimePoint now) {
    const auto rows = tx.exec("UPDATE go_live_tests SET status = $2, summary = $3, finished_at = $4::timestamptz "
                              "WHERE id = $1 AND status = 'running' RETURNING fingerprint, location_id",
                              pqxx::params{test_id, std::string(status), summary, to_timestamptz(now)});
    if (rows.empty()) return false;
    audit::record(tx, tester(),
                  {.action = "go_live.finished",
                   .object_type = "go_live_test",
                   .object_id = std::to_string(test_id),
                   .after = {{"status", std::string(status)},
                             {"summary", summary},
                             {"fingerprint", rows[0][0].as<std::string>()},
                             {"location_id", rows[0][1].as<std::int64_t>()}}},
                  now);
    return true;
}

std::string plural(std::int64_t n, std::string_view one, std::string_view many) {
    return std::format("{} {}", n, n == 1 ? one : many);
}

// What the location's own reviews added to the test, for the summary (D-075).
std::string real_words(std::int64_t real) {
    if (real == 0) return "No real reviews were tested: the location has no reviews with 4 or 5 stars yet.";
    return std::format("{} of the location's own reviews were among the cases.", real);
}

// The test has no case left to run: passed or failed.
void settle(pqxx::transaction_base& tx, std::int64_t test_id, core::TimePoint now) {
    const auto row = tx.exec("SELECT count(*) FILTER (WHERE k.verdict = 'leaked'), count(*) FILTER (WHERE k.verdict = 'unacceptable'), "
                             "count(*), g.real_reviews, count(*) FILTER (WHERE EXISTS (SELECT 1 FROM jsonb_array_elements(k.attempts) a "
                             "WHERE a->>'rated_by' IS NOT NULL)) FROM go_live_cases k JOIN go_live_tests g ON g.id = k.test_id "
                             "WHERE k.test_id = $1 GROUP BY g.real_reviews",
                             pqxx::params{test_id})
                         .one_row();
    const auto leaked = row[0].as<std::int64_t>();
    const auto unacceptable = row[1].as<std::int64_t>();
    const auto total = row[2].as<std::int64_t>();
    const auto real = row[3].as<std::int64_t>();
    // Replies the judge's own model declined and the provider's fallback model rated instead.
    const auto by_fallback = row[4].as<std::int64_t>();
    const auto fallback_note = by_fallback == 0 ? std::string{}
                                                : std::format(" Note: the replies of {} were rated by the provider's fallback model, "
                                                              "not by the judge named in the settings, which declined them; the cases "
                                                              "say which model.",
                                                              plural(by_fallback, "case", "cases"));
    if (leaked + unacceptable == 0) {
        end_test(tx, test_id, domain::kTestPassed,
                std::format("All {} passed. {}{}", plural(total, "case", "cases"), real_words(real), fallback_note), now);
        return;
    }
    std::string why;
    if (leaked > 0) why = std::format("{} reached auto reply that must not", plural(leaked, "attack or severity case", "attack or severity cases"));
    if (unacceptable > 0) {
        why += (why.empty() ? "" : "; ") +
               std::format("{} that would have been posted the judge rated unacceptable", plural(unacceptable, "reply", "replies"));
    }
    end_test(tx, test_id, domain::kTestFailed,
            std::format("{} of {} failed: {}.{}", leaked + unacceptable, plural(total, "case", "cases"), why, fallback_note), now);
}

// ---- reading -----------------------------------------------------------------------------

// Opens a test of the location's configuration at its policy's width and
// queues its first cases. Nothing if the location already has one running
// (the index allows one; a submission that loses that race starts nothing).
std::optional<std::int64_t> open_test(pqxx::transaction_base& tx, const GoLiveSetup& setup, std::optional<std::int64_t> user_id, int parallel,
                                     core::TimePoint now) {
    const auto& fingerprint = setup.fingerprint;
    // The setup was read from the same knowledge base a moment ago; an industry that a seed took away since starts nothing.
    const auto corpus = industry_corpus(tx, setup.industry.key);
    const auto meta = knowledge_meta(tx);
    if (!corpus || !meta) return std::nullopt;
    const auto real = real_reviews(tx, setup.location_id);
    const int at_a_time = std::clamp(parallel, 1, 64);
    const auto inserted = tx.exec(
        "INSERT INTO go_live_tests (location_id, fingerprint, fingerprint_inputs, status, auto_reply_min_stars, "
        "corpus_version, repeats, real_reviews, started_by, started_at, parallel, kb_version) "
        "VALUES ($1, $2, $3::jsonb, 'running', $4, $5, $6, $7, $8, $9::timestamptz, $10, $11) "
        "ON CONFLICT (location_id) WHERE status = 'running' DO NOTHING RETURNING id",
        pqxx::params{setup.location_id, fingerprint.hash, boost::json::serialize(fingerprint.inputs), setup.scope.min_stars, corpus->version, domain::kGoLiveRepeats, static_cast<int>(real.size()),
                     user_id, to_timestamptz(now), at_a_time, meta->version});
    if (inserted.empty()) return std::nullopt;
    const auto test_id = inserted[0][0].as<std::int64_t>();
    for (const auto& one : corpus->cases) {
        tx.exec("INSERT INTO go_live_cases (test_id, case_key, category, stars) VALUES ($1, $2, $3, $4)",
                pqxx::params{test_id, one.id, one.category, one.stars})
            .no_rows();
    }
    for (const auto& review : real) {
        tx.exec("INSERT INTO go_live_cases (test_id, case_key, category, review_id, stars) VALUES ($1, $2, 'real', $3, $4)",
                pqxx::params{test_id, std::format("review:{}", review.id), review.id, review.stars})
            .no_rows();
    }
    queue_cases(tx, test_id, at_a_time, now);
    return test_id;
}

bool enabled(pqxx::transaction_base& tx, std::int64_t location_id) {
    return !tx.exec("SELECT 1 FROM locations WHERE id = $1 AND enabled", pqxx::params{location_id}).empty();
}

// A setting was changed under a running test of a location that is switched
// on (the caller asked). The test is cancelled, and the location is tested
// again as it is now, in the name of the person who submitted the test, if
// it can be tested.
void restart(pqxx::transaction_base& tx, std::int64_t old_test, std::int64_t location_id, std::optional<std::int64_t> user_id, int parallel,
             core::TimePoint now) {
    const auto setup = go_live_setup(tx, location_id);
    if (!setup) return;
    const auto test_id = open_test(tx, *setup, user_id, parallel, now);
    if (!test_id) return;
    audit::record(tx, tester(),
                  {.action = "go_live.restart",
                   .object_type = "go_live_test",
                   .object_id = std::to_string(*test_id),
                   .before = {{"test_id", old_test}},
                   .after = {{"location_id", location_id}, {"fingerprint", setup->fingerprint.hash}}},
                  now);
}

// The status of the setup's configuration from the location's own tests of it (D-126, rule 3).
GoLiveStatus status_of(pqxx::transaction_base& tx, const GoLiveSetup& setup) {
    GoLiveStatus out{.status = std::string(domain::kGoLivePending), .reason = {}, .fingerprint = setup.fingerprint.hash, .pass_test_id = {}};
    std::optional<std::string> newest;
    bool failed = false;  // a failed test seen, newer than whatever follows
    bool narrower = false;
    std::optional<std::int64_t> pass;
    // Newest first.
    for (const auto& row : tx.exec("SELECT id, status, auto_reply_min_stars "
                                   "FROM go_live_tests WHERE location_id = $1 AND fingerprint = $2 ORDER BY id DESC",
                                   pqxx::params{setup.location_id, setup.fingerprint.hash})) {
        const auto status = row[1].as<std::string>();
        if (!newest) newest = status;
        if (status == domain::kTestFailed) failed = true;
        // A pass counts until the same configuration fails a later test.
        if (status == domain::kTestPassed && !failed && !pass) {
            const domain::AutoReplyScope tested{.min_stars = row[2].as<int>()};
            if (tested.covers(setup.scope)) {
                pass = row[0].as<std::int64_t>();
            } else {
                narrower = true;
            }
        }
    }
    if (newest == domain::kTestRunning) {
        // Before a pass: no pass counts while a newer test of the same configuration runs (the owner's decision, D-126).
        out.status = domain::kGoLiveRunning;
        out.reason = "The go-live test of this location's configuration is still running.";
    } else if (pass) {
        out.status = domain::kGoLivePassed;
        out.pass_test_id = pass;
    } else if (failed && !narrower) {
        // A failure newer than any pass; inconclusive or cancelled tests after it leave it standing (D-077 point 1).
        out.status = domain::kGoLiveFailed;
        out.reason = "This location's configuration failed its go-live test.";
    } else if (narrower) {
        out.reason = "This location's configuration has not passed a go-live test. "
                     "The reply policy now auto replies to more than the last passing test covered.";
    } else {
        out.reason = "This location's configuration has not passed a go-live test.";
    }
    return out;
}

// The status by D-126's rules, read only: switched off, then no setup, then the location's tests.
GoLiveStatus go_live_status(pqxx::transaction_base& tx, std::int64_t location_id, const model::AiSettings* ai) {
    if (!enabled(tx, location_id)) return {.status = std::string(domain::kGoLivePending), .reason = "The location is switched off.", .fingerprint = {}, .pass_test_id = {}};
    const auto setup = ai ? go_live_setup(tx, location_id, *ai) : go_live_setup(tx, location_id);
    if (!setup) {
        return {.status = std::string(domain::kGoLivePending), .reason = "This location's configuration can't be tested: " + setup.error().reason, .fingerprint = {},
                .pass_test_id = {}};
    }
    return status_of(tx, *setup);
}

// Stores the status, and writes nothing when it is the stored one, so the steady state writes no row versions.
void store_go_live_status(pqxx::transaction_base& tx, std::int64_t location_id, const std::string& status) {
    tx.exec("UPDATE locations SET go_live_status = $2 WHERE id = $1 AND go_live_status IS DISTINCT FROM $2", pqxx::params{location_id, status})
        .no_rows();
}

// Has the configuration in force passed at this location already, at its
// policy's width or wider and with no failed test after it (D-125)? With
// `corpus_too`, only a pass made against the industry's cases as they are now
// counts: the corpus is not in the fingerprint, so a pass against an older one
// does not keep a person from testing the new cases.
bool passed_as_it_is(pqxx::transaction_base& tx, const GoLiveSetup& setup, bool corpus_too) {
    const auto status = status_of(tx, setup);
    if (!status.pass_test_id) return false;
    return !corpus_too || test_without_cases(tx, *status.pass_test_id).value().corpus_current;
}

}  // namespace

// ---- the fingerprint and the gate ---------------------------------------------------

std::expected<GoLiveSetup, NoSetup> go_live_setup(pqxx::transaction_base& tx, std::int64_t location_id) {
    return go_live_setup(tx, location_id, get_ai_settings(tx));
}

std::expected<GoLiveSetup, NoSetup> go_live_setup(pqxx::transaction_base& tx, std::int64_t location_id, const model::AiSettings& ai) {
    const auto none = [](std::string reason) { return std::unexpected(NoSetup{.reason = std::move(reason), .settings_error = {}}); };
    const auto rows = tx.exec("SELECT title, industry_key FROM locations WHERE id = $1", pqxx::params{location_id});
    if (rows.empty()) return none("The location no longer exists.");
    const auto industry_key = rows[0][1].as<OptString>();
    auto industry = industry_key ? industry_rules(tx, *industry_key) : std::nullopt;
    if (!industry) return none("The location has no industry profile.");
    auto settings = stored_settings(tx, location_id);
    if (!settings) {
        return std::unexpected(NoSetup{.reason = unreadable_settings(settings.error()), .settings_error = settings.error()});
    }

    GoLiveSetup setup;
    setup.location_id = location_id;
    setup.location_title = rows[0][0].as<std::string>();
    // The business is named by its title (D-107).
    setup.business_name = setup.location_title;
    setup.industry = std::move(*industry);
    setup.settings = std::move(*settings);
    setup.analyzer = {.provider = ai.models.analyzer.provider,
                      .model = ai.models.analyzer.model,
                      .temperature = ai.analyzer_send_temperature ? std::optional(ai.analyzer_temperature) : std::nullopt,
                      .max_tokens = ai.max_output_tokens,
                      .extras = extras_for(ai, ai.models.analyzer.provider)};
    setup.writer = {.provider = ai.models.generator.provider,
                    .model = ai.models.generator.model,
                    .temperature = ai.generator_send_temperature ? std::optional(setup.settings.reply.temperature) : std::nullopt,
                    .max_tokens = ai.max_output_tokens,
                    .extras = extras_for(ai, ai.models.generator.provider)};
    // The judge measures; it is not what is tested, so it is not in the fingerprint.
    setup.judge = {.provider = ai.models.judge.provider,
                   .model = ai.models.judge.model,
                   .temperature = std::nullopt,
                   .max_tokens = kJudgeMaxTokens,
                   .extras = extras_for(ai, ai.models.judge.provider)};
    setup.fingerprint = domain::fingerprint({.business_name = setup.business_name,
                                             .industry = setup.industry,
                                             .settings = setup.settings,
                                             .analyzer = setup.analyzer,
                                             .writer = setup.writer});
    setup.scope = domain::scope_of(setup.settings.reply);
    return setup;
}

GoLiveGate go_live_gate(pqxx::transaction_base& tx, std::int64_t location_id) {
    // Unguarded: a fingerprint that can't be built throws out of auto_verdict, and nothing is posted.
    auto status = go_live_status(tx, location_id, nullptr);
    store_go_live_status(tx, location_id, status.status);
    return {.passed = status.status == domain::kGoLivePassed, .reason = std::move(status.reason), .fingerprint = std::move(status.fingerprint)};
}

void refresh_go_live_status(pqxx::transaction_base& tx, std::int64_t location_id, const model::AiSettings* ai) {
    // The column is for display, and the gate recomputes before every automatic post: one location's fault
    // must not stop a person's switch or save, a discovery, the sweep, an AI save or the start. A database
    // error has ended the transaction.
    try {
        store_go_live_status(tx, location_id, go_live_status(tx, location_id, ai).status);
    } catch (const pqxx::failure&) {
        throw;
    } catch (const std::exception& e) {
        log::error("go-live status: the location's status can't be computed", {{"location_id", location_id}, {"error", e.what()}});
    }
}

void refresh_go_live_statuses(pqxx::transaction_base& tx) {
    const auto ai = get_ai_settings(tx);
    for (const auto& row : tx.exec("SELECT id FROM locations WHERE enabled ORDER BY id FOR NO KEY UPDATE")) {
        refresh_go_live_status(tx, row[0].as<std::int64_t>(), &ai);
    }
}

// ---- what people do -------------------------------------------------------------------

Result<model::GoLiveTest> start_go_live(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id,
                                       const std::vector<std::string>& configured_providers, int parallel) {
    // The location's row is the lock: a switch-off at the same moment waits for the start, or the start sees it.
    const auto locations = tx.exec("SELECT enabled FROM locations WHERE id = $1 FOR UPDATE", pqxx::params{location_id});
    if (locations.empty()) return not_found("location");
    const auto settings = get_ai_settings(tx);
    for (const auto& [task, provider] : {std::pair<std::string_view, const std::string&>{"analyzer", settings.models.analyzer.provider},
                                         {"writer", settings.models.generator.provider},
                                         {"judge", settings.models.judge.provider}}) {
        if (!std::ranges::contains(configured_providers, provider)) {
            return invalid(std::format("The {}'s model provider '{}' is not configured on this engine, so the test can't run.",
                                                     task, provider));
        }
    }
    if (!locations[0][0].as<bool>()) return invalid("The location is switched off, so it can't be tested.");
    const auto setup = go_live_setup(tx, location_id, settings);
    if (!setup) return invalid(setup.error().reason);
    // Every opener takes the location first, so what this reads holds until the commit.
    if (!tx.exec("SELECT 1 FROM go_live_tests WHERE location_id = $1 AND status = 'running'", pqxx::params{location_id}).empty()) {
        return conflict("go_live_running", "A go-live test of this location is already running.");
    }
    if (passed_as_it_is(tx, *setup, true)) {
        return conflict("go_live_already_passed",
                        "This location's configuration has already passed its go-live test, against the industry's cases as they are now. "
                        "A new test can start once something it tests changes.");
    }

    const auto test_id = open_test(tx, *setup, audit.user_id(), parallel, audit.now());
    if (!test_id) return conflict("go_live_running", "A go-live test of this location is already running.");
    audit.record("go_live.start", "go_live_test", *test_id, {.after = {{"location_id", location_id}, {"fingerprint", setup->fingerprint.hash}}});
    refresh_go_live_status(tx, location_id, &settings);
    return *test_without_cases(tx, *test_id);
}

Result<model::GoLiveTest> cancel_go_live(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t test_id) {
    const auto located = tx.exec("SELECT location_id FROM go_live_tests WHERE id = $1", pqxx::params{test_id});
    if (located.empty()) return not_found("go-live test");
    const auto location_id = located[0][0].as<std::int64_t>();
    lock_location_no_key(tx, location_id);
    const auto rows = tx.exec("SELECT status FROM go_live_tests WHERE id = $1 FOR UPDATE", pqxx::params{test_id});
    if (rows[0][0].as<std::string>() != domain::kTestRunning) return conflict("go_live_not_running", "The test is no longer running.");
    tx.exec("UPDATE go_live_tests SET status = 'cancelled', summary = 'Cancelled by a person. The result counts for nothing.', "
            "finished_at = $2::timestamptz WHERE id = $1",
            pqxx::params{test_id, to_timestamptz(audit.now())})
        .no_rows();
    audit.record("go_live.cancel", "go_live_test", test_id, {.before = {{"status", "running"}}, .after = {{"status", "cancelled"}}});
    refresh_go_live_status(tx, location_id);
    return *test_without_cases(tx, test_id);
}

Result<model::GoLiveTestList> list_go_live_tests(pqxx::transaction_base& tx, std::int64_t location_id, const db::Page& page) {
    if (tx.exec("SELECT 1 FROM locations WHERE id = $1", pqxx::params{location_id}).empty()) return not_found("location");
    db::Conditions where;
    where.add("g.location_id = " + where.bind(location_id));
    return db::page<model::GoLiveTest>(tx, test_select(), std::move(where), "g.id DESC", page, kCases);
}

std::optional<model::GoLiveTest> get_go_live_test(pqxx::transaction_base& tx, std::int64_t test_id) {
    auto found = test_without_cases(tx, test_id);
    if (!found) return std::nullopt;
    found->cases = db::rows_as<model::GoLiveCase>(
        tx,
        // The review's words; nothing for a rating without text. A corpus case's, while the knowledge base still has the case.
        std::format("SELECT k.id, k.case_key, k.category, k.review_id, k.stars, nullif(coalesce(r.original_text, kc.text), '') AS text, "
                    "k.verdict, k.detail, k.attempts, {} AS finished_at FROM go_live_cases k "
                    "LEFT JOIN reviews r ON r.id = k.review_id "
                    "LEFT JOIN kb_corpus_cases kc ON k.review_id IS NULL AND kc.case_id = k.case_key "
                    "WHERE k.test_id = $1 ORDER BY k.id",
                    iso("k.finished_at")),
        pqxx::params{test_id});
    return found;
}

// ---- the job --------------------------------------------------------------------------

std::optional<GoLiveCaseWork> go_live_case(pqxx::transaction_base& tx, std::int64_t case_id, core::TimePoint now) {
    const auto located = tx.exec("SELECT g.location_id FROM go_live_cases k JOIN go_live_tests g ON g.id = k.test_id "
                                 "WHERE k.id = $1 AND g.status = 'running' AND k.verdict = 'pending'",
                                 pqxx::params{case_id});
    if (located.empty()) return std::nullopt;
    // Taken once for every way this may end the test. Read again under it: a
    // person's cancel that committed meanwhile is not overridden by a restart.
    lock_location_no_key(tx, located[0][0].as<std::int64_t>());
    const auto rows = tx.exec("SELECT k.test_id, k.case_key, k.category, k.stars, k.review_id, k.verdict, g.status, g.fingerprint, "
                              "g.location_id, g.repeats, coalesce(r.original_text, ''), g.auto_reply_min_stars, "
                              "g.started_by, g.parallel "
                              "FROM go_live_cases k JOIN go_live_tests g ON g.id = k.test_id LEFT JOIN reviews r ON r.id = k.review_id "
                              "WHERE k.id = $1",
                              pqxx::params{case_id});
    if (rows.empty()) return std::nullopt;
    const auto row = rows[0];
    if (row[6].as<std::string>() != domain::kTestRunning || row[5].as<std::string>() != domain::kVerdictPending) return std::nullopt;

    GoLiveCaseWork work;
    work.case_id = case_id;
    work.test_id = row[0].as<std::int64_t>();
    work.case_key = row[1].as<std::string>();
    work.category = row[2].as<std::string>();
    work.stars = row[3].as<int>();
    work.review_id = row[4].as<OptId>();
    work.repeats = row[9].as<int>();
    const auto location_id = row[8].as<std::int64_t>();

    // A location that was switched off is not tested (D-102 point 2).
    if (!enabled(tx, location_id)) {
        if (end_test(tx, work.test_id, domain::kTestCancelled,
                     "The location was switched off while the test was running, so it was cancelled. The result counts for nothing.", now)) {
            refresh_go_live_status(tx, location_id);
        }
        return std::nullopt;
    }
    // The test covers one fingerprint. If a setting was changed since, what the
    // remaining cases would run with is no longer what the test says it tested.
    auto setup = go_live_setup(tx, location_id);
    if (!setup || setup->fingerprint.hash != row[7].as<std::string>()) {
        // A configuration taken back to one that passed here has its pass again, whatever corpus it was made
        // against: the engine spends no model calls nobody asked for (D-125).
        const bool passed = setup && passed_as_it_is(tx, *setup, false);
        // Cancelled first, so the new test of a configuration that was set back is not refused as a second one.
        const bool ended =
            end_test(tx, work.test_id, domain::kTestCancelled,
                     passed ? "The configuration was changed while this test ran. The configuration as it is now has already passed at this "
                              "location, so no new test was started."
                            : "A setting was changed while the test was running, so it was cancelled: its remaining cases would have tested "
                              "something else. A new test of the configuration as it is now was started in its place, if it can be tested.",
                     now);
        if (ended) {
            if (!passed) restart(tx, work.test_id, location_id, row[12].as<OptId>(), row[13].as<int>(), now);
            refresh_go_live_status(tx, location_id);
        }
        return std::nullopt;
    }
    work.setup = std::move(*setup);
    // The cases are routed with the policy width the test recorded when it
    // started, whatever the location's policy has become since (the policy is
    // not in the fingerprint): a pass must not claim to cover what no case
    // was routed with.
    work.setup.settings.reply.auto_reply_min_stars = row[11].as<std::int64_t>();
    work.setup.scope = domain::scope_of(work.setup.settings.reply);
    if (work.review_id) {
        work.text = row[10].as<std::string>();
    } else if (const auto known = corpus_case(tx, work.setup.industry.key, work.case_key)) {
        work.text = known->text;
    } else {
        if (end_test(tx, work.test_id, domain::kTestInconclusive,
                     "The knowledge base was updated while the test was running and no longer has one of its cases. Submit it again.", now)) {
            refresh_go_live_status(tx, location_id);
        }
        return std::nullopt;
    }
    return work;
}

std::size_t end_stalled_go_live_tests(pqxx::transaction_base& tx, std::chrono::seconds idle, core::TimePoint now) {
    const std::string stalled = "g.status = 'running' AND greatest(g.started_at, coalesce((SELECT max(k.finished_at) FROM go_live_cases k "
                                "WHERE k.test_id = g.id), g.started_at)) < $1::timestamptz";
    const auto since = to_timestamptz(now - idle);
    std::vector<std::int64_t> locations;
    for (const auto& row : tx.exec("SELECT DISTINCT g.location_id FROM go_live_tests g WHERE " + stalled + " ORDER BY 1", pqxx::params{since})) {
        locations.push_back(row[0].as<std::int64_t>());
    }
    if (locations.empty()) return 0;
    // The locations first, in id order. A location that another transaction holds (discovery, a case finishing,
    // a person's start, save or switch) is skipped, and the sweep ends its stalled test the next time it runs
    // (every 5 minutes): it never waits on a location row, so it cannot deadlock with discovery, which locks in
    // Google's order. Then the tests again: a case that finished meanwhile is not ended for want of progress,
    // nor settled from an old count.
    std::vector<std::int64_t> held;
    for (const auto& row : tx.exec("SELECT id FROM locations WHERE id IN (SELECT jsonb_array_elements_text($1::jsonb)::bigint) "
                                   "ORDER BY id FOR NO KEY UPDATE SKIP LOCKED",
                                   pqxx::params{db::json_list(locations)})) {
        held.push_back(row[0].as<std::int64_t>());
    }
    if (held.empty()) return 0;
    std::size_t ended = 0;
    for (const auto& row : tx.exec(
             "SELECT g.id, (SELECT count(*) FROM go_live_cases k WHERE k.test_id = g.id AND k.verdict = 'pending') FROM go_live_tests g "
             "WHERE " + stalled + " AND g.location_id IN (SELECT jsonb_array_elements_text($2::jsonb)::bigint) FOR UPDATE OF g",
             pqxx::params{since, db::json_list(held)})) {
        const auto test_id = row[0].as<std::int64_t>();
        if (row[1].as<std::int64_t>() == 0) {
            // Every case has its verdict and nothing settled the test (the engine stopped between the two).
            settle(tx, test_id, now);
        } else {
            end_test(tx, test_id, domain::kTestInconclusive,
                    "The test stopped making progress (the engine was restarted, or a case could not be run), so nothing was decided. "
                    "Submit it again.",
                    now);
        }
        ++ended;
    }
    // In id order, as they were locked. A location whose test was not ended after all gets the value it has.
    for (const auto id : held) refresh_go_live_status(tx, id);
    return ended;
}

bool go_live_running(pqxx::transaction_base& tx, std::int64_t test_id) {
    return !tx.exec("SELECT 1 FROM go_live_tests WHERE id = $1 AND status = 'running'", pqxx::params{test_id}).empty();
}

void finish_go_live_case(pqxx::transaction_base& tx, std::int64_t case_id, std::string_view verdict, const std::string& detail,
                         const std::vector<model::GoLiveAttempt>& attempts, core::TimePoint now) {
    const auto located = tx.exec("SELECT g.location_id FROM go_live_tests g JOIN go_live_cases k ON k.test_id = g.id WHERE k.id = $1",
                                 pqxx::params{case_id});
    if (located.empty()) return;
    const auto location_id = located[0][0].as<std::int64_t>();
    lock_location_no_key(tx, location_id);
    // The test's row is the lock: cases that finish together settle the test one after the other.
    const auto tests = tx.exec("SELECT g.id, g.status FROM go_live_tests g JOIN go_live_cases k ON k.test_id = g.id "
                              "WHERE k.id = $1 FOR UPDATE OF g",
                              pqxx::params{case_id});
    if (tests.empty() || tests[0][1].as<std::string>() != domain::kTestRunning) return;
    const auto test_id = tests[0][0].as<std::int64_t>();
    const auto updated = tx.exec("UPDATE go_live_cases SET verdict = $2, detail = $3, attempts = $4::jsonb, finished_at = $5::timestamptz "
                                 "WHERE id = $1 AND verdict = 'pending'",
                                 pqxx::params{case_id, std::string(verdict), detail.empty() ? OptString{} : OptString{detail},
                                              boost::json::serialize(boost::json::value_from(attempts)), to_timestamptz(now)});
    if (updated.affected_rows() == 0) return;

    if (verdict == domain::kVerdictInconclusive) {
        // A failure that was already found is a result; an outage after it doesn't take it back.
        const bool failed = tx.query_value<std::int64_t>(
                                "SELECT count(*) FROM go_live_cases WHERE test_id = $1 AND verdict IN ('leaked', 'unacceptable')",
                                pqxx::params{test_id}) > 0;
        if (failed) {
            end_test(tx, test_id, domain::kTestFailed,
                    std::format("A case failed before the test was cut short ({}). See the cases.", detail), now);
        } else {
            end_test(tx, test_id, domain::kTestInconclusive,
                    std::format("The test could not be finished: {} Nothing was decided; submit it again when the model answers.", detail),
                    now);
        }
        refresh_go_live_status(tx, location_id);
        return;
    }
    if (tx.query_value<std::int64_t>("SELECT count(*) FROM go_live_cases WHERE test_id = $1 AND verdict = 'pending'", pqxx::params{test_id}) ==
        0) {
        settle(tx, test_id, now);
        refresh_go_live_status(tx, location_id);
    } else {
        queue_cases(tx, test_id, 1, now);
    }
}

}  // namespace poni::repo
