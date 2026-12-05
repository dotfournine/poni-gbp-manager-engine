// Location discovery and review sync against a real PostgreSQL and a fake
// GBP account: what gets stored, what counts as a change, when a review is
// marked removed, and that running anything twice changes nothing.

#include "db/repo_auth.hpp"
#include "db/repo_reviews.hpp"
#include "engine_fixture.hpp"
#include "fakes.hpp"
#include "jobs/analysis.hpp"
#include "jobs/scheduler.hpp"
#include "jobs/sync.hpp"
#include "jobs/worker.hpp"

#include "connectors/google/places.hpp"
#include "core/rate_limiter.hpp"

#include <boost/json/parse.hpp>
#include <gmock/gmock.h>

#include <algorithm>
#include <string>
#include <vector>

using namespace poni;
using namespace std::chrono_literals;
using gbp::ApiError;
using test::make_review;

namespace {

constexpr std::string_view kAccount = "111";
using test::kBuffet;
using test::kSpa;

class SyncTest : public test::EngineTest {
protected:
    void SetUp() override {
        EngineTest::SetUp();
        gbp_.add_location(std::string(kSpa), "Spa");
        gbp_.add_location(std::string(kBuffet), "Buffet");
        sync_.emplace(db(), clock_, gbp_, places_, queue(), jobs::SyncOptions{});
    }

    // Discovers both locations and switches the spa on, with no client (D-102). Returns the spa's id.
    std::int64_t enabled_spa() {
        await(sync_->discover_locations());
        const auto spa = location_id(kSpa);
        switch_location(spa, true);
        return spa;
    }

    // `n` reviews of the spa, r1 the oldest, one minute apart.
    void seed_reviews(int n) {
        for (int i = 1; i <= n; ++i) {
            const auto time = std::format("2026-10-{:02}T{:02}:{:02}:00Z", 1 + i / 1440, (i / 60) % 24, i % 60);
            gbp_.put(make_review(kAccount, kSpa, std::format("r{}", i), "FIVE", "Lovely", time, time, "Thank you!"));
        }
    }

    std::vector<std::string> events(const std::string& review_id) {
        pqxx::work tx{conn()};
        std::vector<std::string> out;
        for (const auto& row : tx.exec("SELECT e.kind || ':' || e.source FROM review_events e JOIN reviews r ON r.id = e.review_id "
                                       "WHERE r.google_review_id = $1 ORDER BY e.id",
                                       pqxx::params{review_id})) {
            out.push_back(row[0].as<std::string>());
        }
        return out;
    }

    std::string zone_of(std::string_view google_location_id) {
        return value<std::string>(std::format("SELECT time_zone FROM locations WHERE google_location_id = '{}'", google_location_id));
    }

    test::FakeGbp gbp_;
    std::optional<jobs::Sync> sync_;
};

}  // namespace

// ---- locations -------------------------------------------------------------------

TEST_F(SyncTest, DiscoveryStoresLocationsOnceAndAuditsTheNewOnes) {
    await(sync_->discover_locations());
    await(sync_->discover_locations());

    EXPECT_EQ(count("locations"), 2);
    EXPECT_EQ(count("locations WHERE google_account_id = '111' AND access_status = 'active' AND client_id IS NULL"), 2);
    EXPECT_EQ(value<std::string>("SELECT raw->>'title' FROM locations WHERE google_location_id = '9001'"), "Spa");
    EXPECT_EQ(count("audit_log WHERE action = 'location.discovered' AND actor = 'system:location-discovery'"), 2);
    EXPECT_EQ(count("integration_status WHERE name = 'location_discovery' AND last_ok_at IS NOT NULL AND last_error IS NULL"), 1);
}

TEST_F(SyncTest, ALocationMissingTwiceIsLostAndComesBack) {
    await(sync_->discover_locations());
    const auto buffet = gbp_.locations.back();
    gbp_.locations.pop_back();

    await(sync_->discover_locations());
    EXPECT_EQ(count("locations WHERE access_status = 'lost'"), 0) << "one miss can be a hiccup on Google's side";

    clock_.advance(15min);
    await(sync_->discover_locations());
    EXPECT_EQ(count("locations WHERE google_location_id = '9002' AND access_status = 'lost' AND access_lost_at IS NOT NULL"), 1);
    EXPECT_EQ(count("audit_log WHERE action = 'location.access_lost'"), 1);

    gbp_.locations.push_back(buffet);
    await(sync_->discover_locations());
    EXPECT_EQ(count("locations WHERE access_status = 'active' AND access_lost_at IS NULL AND missed_discoveries = 0"), 2);
    EXPECT_EQ(count("audit_log WHERE action = 'location.access_restored'"), 1);
}

TEST_F(SyncTest, AFailedDiscoveryNeverMarksAnythingLost) {
    await(sync_->discover_locations());
    gbp_.fail_locations = ApiError{ApiError::Kind::unavailable, 503, "HTTP 503"};
    await(sync_->discover_locations());
    await(sync_->discover_locations());
    gbp_.fail_locations.reset();
    gbp_.fail_accounts = ApiError{ApiError::Kind::unauthenticated, 401, "HTTP 401 token revoked"};
    await(sync_->discover_locations());

    EXPECT_EQ(count("locations WHERE access_status = 'active' AND missed_discoveries = 0"), 2);
    EXPECT_EQ(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'location_discovery'"),
              "HTTP 401 token revoked");
}

TEST_F(SyncTest, AMovedLocationKeepsItsRowAndRebindsTheAccount) {
    await(sync_->discover_locations());
    gbp_.account_id = "222";  // the managing account changed (architecture section 3)
    await(sync_->discover_locations());
    EXPECT_EQ(count("locations"), 2);
    EXPECT_EQ(count("locations WHERE google_account_id = '222'"), 2);
    EXPECT_EQ(count("audit_log WHERE action = 'location.account_changed'"), 2);
}

TEST_F(SyncTest, ALocationListedUnderTwoAccountsIsAppliedOnceAndKeepsItsAccount) {
    const auto spa = gbp_.locations.front();
    const auto apply = [&](const std::vector<repo::SeenLocation>& seen) {
        pqxx::work tx{conn()};
        const auto outcome = repo::apply_discovery(tx, seen, {}, clock_.now());
        tx.commit();
        return outcome.seen;
    };
    // New: under the first account listed.
    EXPECT_EQ(apply({{"111", spa, "America/New_York"}, {"222", spa, "America/New_York"}}), 1);
    // Known: under the account it has, wherever that is listed, run after run.
    for (int run = 0; run < 2; ++run) {
        clock_.advance(15min);
        EXPECT_EQ(apply({{"222", spa}, {"111", spa}}), 1);
    }
    EXPECT_EQ(count("locations WHERE google_account_id = '111'"), 1);
    EXPECT_EQ(count("audit_log WHERE action = 'location.account_changed'"), 0);
}

// ---- a new location's time zone (D-109) -------------------------------------------

TEST_F(SyncTest, ANewLocationGetsItsZoneFromPlacesAndAKnownOneAsksNothing) {
    places_.zones["place-9002"] = "America/Chicago";
    await(sync_->discover_locations());
    EXPECT_EQ(places_.asked, (std::vector<std::string>{"place-9001", "place-9002"})) << "once each, by its place id";
    EXPECT_EQ(zone_of(kSpa), "America/New_York");
    EXPECT_EQ(zone_of(kBuffet), "America/Chicago");

    // A known location is never sent to Places, whatever the engine remembers: a new Sync remembers nothing.
    sync_.emplace(db(), clock_, gbp_, places_, queue(), jobs::SyncOptions{});
    places_.zones["place-9002"] = "Asia/Tokyo";
    await(sync_->discover_locations());
    EXPECT_EQ(places_.asked.size(), 2u);
    EXPECT_EQ(zone_of(kBuffet), "America/Chicago") << "a known location keeps the zone it was discovered with";
}

TEST_F(SyncTest, APlacesFailureAppliesNothingAndShowsWhy) {
    await(sync_->discover_locations());
    const auto ok_at = value<std::string>("SELECT last_ok_at::text FROM integration_status WHERE name = 'location_discovery'");
    const auto before = value<std::string>("SELECT string_agg(concat_ws('|', title, raw, missed_discoveries, access_status, last_seen_at), ',' "
                                           "ORDER BY id) FROM locations");

    clock_.advance(15min);
    gbp_.locations[0].title = "Spa (renamed)";
    gbp_.locations.pop_back();  // the buffet is missing from this listing
    gbp_.add_location("9003", "Harbor Nails");
    places_.fail = ApiError{ApiError::Kind::permission_denied, 403, "Google Places answered 403 PERMISSION_DENIED"};
    await(sync_->discover_locations());

    EXPECT_EQ(count("locations"), 2) << "the new location is not inserted";
    EXPECT_EQ(value<std::string>("SELECT string_agg(concat_ws('|', title, raw, missed_discoveries, access_status, last_seen_at), ',' "
                                 "ORDER BY id) FROM locations"),
              before)
        << "no title refreshed, no miss counted";
    EXPECT_EQ(value<std::string>("SELECT last_ok_at::text FROM integration_status WHERE name = 'location_discovery'"), ok_at);
    const auto error = value<std::string>("SELECT last_error FROM integration_status WHERE name = 'location_discovery'");
    EXPECT_THAT(error, testing::HasSubstr("Harbor Nails"));
    EXPECT_THAT(error, testing::HasSubstr("403 PERMISSION_DENIED"));
    EXPECT_EQ(places_.asked, (std::vector<std::string>{"place-9001", "place-9002", "place-9003"})) << "only the new one is asked";
}

TEST_F(SyncTest, AZoneTheServerDoesNotKnowAppliesNothing) {
    places_.zones["place-9002"] = "Mars/Olympus_Mons";
    await(sync_->discover_locations());
    EXPECT_EQ(count("locations"), 0);
    EXPECT_THAT(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'location_discovery'"),
                testing::AllOf(testing::HasSubstr("Buffet"), testing::HasSubstr("Mars/Olympus_Mons"), testing::HasSubstr("does not know")));
}

TEST_F(SyncTest, APlaceIdThePlacesRuleRefusesAppliesNothingAndAsksNothing) {
    for (const auto* bad : {"a/b", "..", "place id"}) {
        gbp_.locations[1].metadata->placeId = bad;
        await(sync_->discover_locations());
        EXPECT_EQ(count("locations"), 0) << bad;
        EXPECT_THAT(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'location_discovery'"),
                    testing::HasSubstr("\"Buffet\""));
    }
    gbp_.locations[1].metadata->placeId = std::string(1025, 'p');
    await(sync_->discover_locations());
    EXPECT_EQ(count("locations"), 0);
    EXPECT_TRUE(places_.asked.empty()) << "every new location's place id is checked before any call";

    gbp_.locations[1].metadata->placeId = std::string(1024, 'p');
    await(sync_->discover_locations());
    EXPECT_EQ(count("locations"), 2) << "1,024 characters is a place id";
    EXPECT_EQ(places_.asked.size(), 2u);
}

TEST_F(SyncTest, AFailedRunDoesNotAskAgainForTheZonesItHad) {
    gbp_.add_location("9003", "Harbor Nails");
    places_.zones["place-9002"] = "Nowhere/Land";
    await(sync_->discover_locations());
    EXPECT_EQ(count("locations"), 0);
    EXPECT_EQ(places_.asked, (std::vector<std::string>{"place-9001", "place-9002"})) << "it stops at the failing one";

    places_.zones["place-9002"] = "Asia/Tokyo";
    await(sync_->discover_locations());
    EXPECT_EQ(places_.asked, (std::vector<std::string>{"place-9001", "place-9002", "place-9002", "place-9003"}));
    EXPECT_EQ(count("locations"), 3);
    EXPECT_EQ(zone_of(kSpa), "America/New_York");
    EXPECT_EQ(zone_of(kBuffet), "Asia/Tokyo");
    EXPECT_EQ(count("integration_status WHERE name = 'location_discovery' AND last_error IS NULL AND last_ok_at IS NOT NULL"), 1);
}

TEST_F(SyncTest, ALocationNotOnMapsYetWaitsAndTheRestIsApplied) {
    gbp_.add_location("9003", "Old Branch");
    await(sync_->discover_locations());
    ASSERT_EQ(count("locations"), 3);

    // Google lists the buffet's twin, not on Maps yet; the old branch is gone, and a new one is on Maps.
    clock_.advance(15min);
    std::erase_if(gbp_.locations, [](const gbp::Location& l) { return l.name == "locations/9003"; });
    gbp_.add_location("9004", "Waiting Buffet");
    gbp_.locations.back().metadata->placeId.reset();
    gbp_.add_location("9005", "New Branch");
    await(sync_->discover_locations());

    EXPECT_EQ(count("locations WHERE google_location_id = '9004'"), 0) << "not inserted";
    EXPECT_EQ(count("locations WHERE google_location_id = '9005' AND time_zone = 'America/New_York'"), 1) << "the rest is applied";
    EXPECT_EQ(count("locations WHERE google_location_id = '9003' AND missed_discoveries = 1"), 1) << "a missing one is counted";
    EXPECT_EQ(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'location_discovery'"),
              "Waiting Buffet is not on Google Maps yet, so its time zone is not known; it is added once it is");
    // Applied, with a note: the success moved, at the same moment as the note.
    EXPECT_EQ(count(std::format("integration_status WHERE name = 'location_discovery' AND last_ok_at = '{}'::timestamptz "
                                "AND last_error_at = last_ok_at AND (detail->>'locations')::int = 3",
                                db::to_timestamptz(clock_.now()))),
              1);
    EXPECT_EQ(std::ranges::count(places_.asked, std::string("place-9005")), 1);

    const auto entries = [&] { return count("audit_log WHERE action = 'location.discovery_deferred'"); };
    EXPECT_EQ(entries(), 1);
    EXPECT_EQ(count("audit_log WHERE action = 'location.discovery_deferred' AND object_type = 'google_location' AND object_id = '9004' "
                    "AND actor = 'system:location-discovery' AND location_id IS NULL"),
              1);
    const auto after = boost::json::parse(value<std::string>("SELECT after::text FROM audit_log WHERE action = 'location.discovery_deferred'"));
    EXPECT_EQ(after, (boost::json::value{{"google_location_id", "9004"},
                                          {"google_account_id", "111"},
                                          {"title", "Waiting Buffet"},
                                          {"reason", "not on Google Maps yet: no place id"}}));

    // A second one waits too, and the first is listed twice, as under two accounts: each is named once.
    gbp_.add_location("9006", "Waiting Nails");
    gbp_.locations.back().metadata->placeId.reset();
    gbp_.locations.push_back(gbp_.locations[gbp_.locations.size() - 3]);
    clock_.advance(15min);
    await(sync_->discover_locations());
    EXPECT_EQ(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'location_discovery'"),
              "Waiting Buffet, Waiting Nails are not on Google Maps yet, so their time zones are not known; they are added once they are");
    EXPECT_EQ(count("integration_status WHERE name = 'location_discovery' AND last_error_at = last_ok_at"), 1);
    EXPECT_EQ(entries(), 2) << "once per location, not once per run";
    EXPECT_EQ(count("audit_log WHERE action = 'location.discovery_deferred' AND object_id = '9004'"), 1);
    gbp_.locations.pop_back();
    gbp_.locations.pop_back();

    // Google gives it a place id: the next run adds it like any new location.
    gbp_.locations[gbp_.locations.size() - 2].metadata->placeId = "place-9004";
    clock_.advance(15min);
    await(sync_->discover_locations());
    EXPECT_EQ(count("locations WHERE google_location_id = '9004' AND time_zone = 'America/New_York'"), 1);
    EXPECT_EQ(count("audit_log WHERE action = 'location.discovered' AND object_id = "
                    "(SELECT id::text FROM locations WHERE google_location_id = '9004')"),
              1);
    EXPECT_EQ(entries(), 2);
    EXPECT_EQ(count("integration_status WHERE name = 'location_discovery' AND last_error IS NULL"), 1);
}

// "Look for new locations" runs the same discovery, through the queue.
TEST_F(SyncTest, APersonsDiscoveryReadsTheZonesTheSameWay) {
    jobs::Registry registry;
    jobs::install(registry, *sync_, nullptr);
    const auto discover_now = [&] {
        as_test([](pqxx::work& tx, audit::Writer& audit) { repo::request_discovery(tx, audit); });
        run_jobs(registry);
    };

    places_.fail = ApiError{ApiError::Kind::unavailable, 0, "network error: timed out"};
    discover_now();
    EXPECT_EQ(count("locations"), 0);
    EXPECT_THAT(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'location_discovery'"),
                testing::HasSubstr("network error"));

    places_.fail.reset();
    places_.zones["place-9002"] = "America/Los_Angeles";
    discover_now();
    EXPECT_EQ(zone_of(kSpa), "America/New_York");
    EXPECT_EQ(zone_of(kBuffet), "America/Los_Angeles");
}

// The real connector, against a scripted HTTP client: Google's answer may quote the key, and nothing of it is kept.
TEST_F(SyncTest, NoPlacesKeyReachesTheStatusTheAuditLogOrTheLocations) {
    constexpr std::string_view key = "test-places-key-0123456789abcdef";
    core::RateLimiter limiter{io_.get_executor(), clock_};
    limiter.configure(std::string(google::kPlacesApi), {.per_minute = 6000, .burst = 100});
    test::FakeHttp http;
    google::HttpPlaceTimeZones places(http, limiter, std::string(key), false);
    jobs::Sync sync(db(), clock_, gbp_, places, queue(), {});

    http.reply(403, std::format(R"({{"error": {{"code": 403, "message": "API key {} is not valid.", "status": "PERMISSION_DENIED"}}}})", key));
    await(sync.discover_locations());
    ASSERT_EQ(http.requests.size(), 1u);
    const auto error = value<std::string>("SELECT last_error FROM integration_status WHERE name = 'location_discovery'");
    EXPECT_THAT(error, testing::HasSubstr("403"));
    EXPECT_THAT(error, testing::Not(testing::HasSubstr(std::string(key))));
    EXPECT_THAT(error, testing::Not(testing::HasSubstr("places.googleapis.com")));

    http.reply(200, R"({"timeZone": {"id": "America/New_York"}})");
    http.reply(200, R"({"timeZone": {"id": "America/Chicago"}})");
    await(sync.discover_locations());
    EXPECT_EQ(count("locations"), 2);
    const auto like = std::format("'%{}%'", key);
    EXPECT_EQ(count("audit_log WHERE concat(before, after, object_id) LIKE " + like), 0);
    EXPECT_EQ(count("integration_status WHERE concat(last_error, detail) LIKE " + like), 0);
    EXPECT_EQ(count("locations WHERE concat(time_zone, raw) LIKE " + like), 0);
}

// ---- reviews: full sync ----------------------------------------------------------

TEST_F(SyncTest, SwitchingALocationOnQueuesOneFullSyncAndPollingWaitsForIt) {
    enabled_spa();
    seed_reviews(3);

    await(sync_->poll_reviews());
    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync'"), 1) << "one job per location and due time";
    clock_.advance(1h);
    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync'"), 1) << "a job still waiting when the hour turns gets no twin";
    EXPECT_EQ(gbp_.batch_calls, 0) << "a location is polled only after its first full sync";
    EXPECT_EQ(count("reviews"), 0);
}

TEST_F(SyncTest, ALocationSwitchedOnAgainWithinTheHourIsFullySyncedAgain) {
    jobs::Registry registry;
    jobs::install(registry, *sync_, nullptr);
    const auto spa = enabled_spa();
    await(sync_->poll_reviews());
    run_jobs(registry);
    ASSERT_EQ(count("jobs WHERE kind = 'reviews.full_sync' AND status = 'succeeded'"), 1);

    switch_location(spa, false);
    clock_.advance(10min);
    switch_location(spa, true);
    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync' AND status = 'queued'"), 1) << "switching on starts a full sync (D-037 point 2)";
}

// A failure moves the due time on as a success does: not retried at every poll, and not stuck behind its spent key.
TEST_F(SyncTest, AFullSyncThatFailedForGoodIsDueAgainAnIntervalLater) {
    jobs::Registry registry;
    jobs::install(registry, *sync_, nullptr);
    const auto spa = enabled_spa();
    gbp_.fail_list = ApiError{ApiError::Kind::unavailable, 503, "HTTP 503"};
    await(sync_->poll_reviews());
    exec("UPDATE jobs SET max_attempts = 1");  // fails for good at its first attempt
    run_jobs(registry);
    ASSERT_EQ(count("jobs WHERE kind = 'reviews.full_sync' AND status = 'failed'"), 1);
    EXPECT_EQ(count(std::format("locations WHERE id = {} AND next_full_sync_at = '{}'::timestamptz", spa, db::to_timestamptz(clock_.now() + 1h))), 1);

    clock_.advance(59min);
    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync'"), 1) << "not due yet";
    clock_.advance(1min);
    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync' AND status = 'queued'"), 1);
}

// A job that finds its location lost still spends the due time it was keyed on: once the location is back,
// it is due again under a key of its own, not stuck behind the spent one (nor holding one of the open places).
TEST_F(SyncTest, AFullSyncSkippedWhileItsLocationWasLostIsDueAgainOnceItIsBack) {
    jobs::Registry registry;
    jobs::install(registry, *sync_, nullptr);
    const auto spa = enabled_spa();
    await(sync_->poll_reviews());
    ASSERT_EQ(count("jobs WHERE kind = 'reviews.full_sync' AND status = 'queued'"), 1);
    exec(std::format("UPDATE locations SET access_status = 'lost' WHERE id = {}", spa));
    run_jobs(registry);
    ASSERT_EQ(count("jobs WHERE kind = 'reviews.full_sync' AND status = 'succeeded'"), 1) << "skipped";
    exec(std::format("UPDATE locations SET access_status = 'active' WHERE id = {}", spa));

    clock_.advance(1h);
    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync' AND status = 'queued'"), 1);
}

TEST_F(SyncTest, AtMostFourFullSyncsAreQueuedOrRunningAtOnce) {
    jobs::Registry registry;
    jobs::install(registry, *sync_, nullptr);
    for (const auto* id : {"9003", "9004", "9005"}) gbp_.add_location(id, id);
    await(sync_->discover_locations());
    for (const auto* id : {"9001", "9002", "9003", "9004", "9005"}) switch_location(location_id(id), true);

    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync'"), 4);
    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync'"), 4);

    run_jobs(registry);
    await(sync_->poll_reviews());
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync' AND status = 'queued'"), 1) << "the fifth, once there is room";
}

TEST_F(SyncTest, FullSyncStoresEveryReviewAcrossPages) {
    const auto spa = enabled_spa();
    seed_reviews(120);  // three pages of 50

    await(sync_->full_sync(spa));

    EXPECT_EQ(count("reviews"), 120);
    EXPECT_EQ(gbp_.list_calls, 3);
    EXPECT_EQ(count("review_events WHERE kind = 'discovered' AND source = 'full_sync'"), 120);
    EXPECT_EQ(count("reviews WHERE reply_text = 'Thank you!' AND reply_origin = 'external' AND rating = 5"), 120);
    const auto detail = boost::json::parse(value<std::string>("SELECT last_full_sync::text FROM locations WHERE id = " + std::to_string(spa)));
    EXPECT_EQ(detail.at("listed").as_int64(), 120);
    EXPECT_EQ(detail.at("new").as_int64(), 120);
    EXPECT_EQ(detail.at("removed").as_int64(), 0);
    EXPECT_EQ(count("locations WHERE reviews_full_synced_at IS NOT NULL AND next_full_sync_at > reviews_full_synced_at "
                    "AND last_sync_error IS NULL"),
              1);
}

TEST_F(SyncTest, SyncingTwiceChangesNothing) {
    const auto spa = enabled_spa();
    seed_reviews(60);
    await(sync_->full_sync(spa));
    const auto changed_before = value<std::string>("SELECT max(last_changed_at)::text FROM reviews");
    // A row's xmin moves when it is rewritten, its xmax when it is locked.
    const std::string versions = "SELECT string_agg(xmin::text || ':' || xmax::text, ',' ORDER BY id) FROM reviews";
    const auto versions_before = value<std::string>(versions);

    clock_.advance(1h);
    await(sync_->full_sync(spa));
    await(sync_->poll_reviews());

    EXPECT_EQ(count("reviews"), 60);
    EXPECT_EQ(count("review_events"), 60);
    EXPECT_EQ(value<std::string>("SELECT max(last_changed_at)::text FROM reviews"), changed_before);
    EXPECT_EQ(value<std::string>(versions), versions_before) << "an unchanged review is neither written nor locked";
    EXPECT_EQ(count("reviews WHERE last_seen_at > first_seen_at"), 0) << "seen less than a day ago";

    clock_.advance(24h);
    await(sync_->full_sync(spa));
    EXPECT_EQ(count("reviews WHERE last_seen_at > first_seen_at"), 60) << "seen again, but not changed";
    EXPECT_EQ(count("review_events"), 60);
}

TEST_F(SyncTest, StoresTheWholeReviewIncludingGooglesTranslationSplit) {
    const auto spa = enabled_spa();
    gbp_.put(make_review(kAccount, kSpa, "zh", "FIVE",
                         "(Translated by Google) A very comfortable experience\n\n(Original)\n很舒服的一次体验",
                         "2026-10-01T10:00:00.123456789Z", "2026-10-02T11:00:00Z"));
    gbp_.put(make_review(kAccount, kSpa, "stars-only", "FOUR", std::nullopt, "2026-10-03T10:00:00Z", "2026-10-03T10:00:00Z"));
    await(sync_->full_sync(spa));

    pqxx::work tx{conn()};
    const auto zh = tx.exec("SELECT original_text, translated_text, language, comment, reviewer_name, google_resource_name, "
                            "raw->>'reviewId', google_created_at::text, reply_text IS NULL, reply_origin IS NULL "
                            "FROM reviews WHERE google_review_id = 'zh'")
                        .one_row();
    EXPECT_EQ(zh[0].as<std::string>(), "很舒服的一次体验");
    EXPECT_EQ(zh[1].as<std::string>(), "A very comfortable experience");
    EXPECT_EQ(zh[2].as<std::string>(), "zh");
    EXPECT_TRUE(zh[3].as<std::string>().starts_with("(Translated by Google)")) << "the comment is kept as Google sent it";
    EXPECT_EQ(zh[4].as<std::string>(), "Reviewer zh");
    EXPECT_EQ(zh[5].as<std::string>(), "accounts/111/locations/9001/reviews/zh");
    EXPECT_EQ(zh[6].as<std::string>(), "zh");
    EXPECT_THAT(zh[7].as<std::string>(), testing::HasSubstr("10:00:00.123456"));
    EXPECT_TRUE(zh[8].as<bool>());
    EXPECT_TRUE(zh[9].as<bool>());

    const auto stars = tx.exec("SELECT rating, comment IS NULL, original_text IS NULL, language IS NULL FROM reviews "
                               "WHERE google_review_id = 'stars-only'")
                           .one_row();
    EXPECT_EQ(stars[0].as<int>(), 4);
    EXPECT_TRUE(stars[1].as<bool>() && stars[2].as<bool>() && stars[3].as<bool>());
}

TEST_F(SyncTest, AReviewWithUnreadableTimestampsIsSkippedNotFatal) {
    const auto spa = enabled_spa();
    seed_reviews(2);
    gbp_.put(make_review(kAccount, kSpa, "odd", "FIVE", "x", "yesterday", "2026-10-03T10:00:00Z"));
    await(sync_->full_sync(spa));
    EXPECT_EQ(count("reviews"), 2);
    EXPECT_EQ(value<std::string>("SELECT last_full_sync->>'skipped' FROM locations WHERE id = " + std::to_string(spa)), "1");
}

TEST_F(SyncTest, AReviewIsRemovedOnlyWhenGoogleSaysItIsGone) {
    const auto spa = enabled_spa();
    seed_reviews(10);
    await(sync_->full_sync(spa));

    gbp_.remove(std::string(kSpa), "r5");        // really gone
    gbp_.hidden_from_lists = {"r6"};             // still there, but Google's list leaves it out
    clock_.advance(1h);
    await(sync_->full_sync(spa));

    EXPECT_EQ(count("reviews WHERE google_review_id = 'r5' AND removed_at IS NOT NULL"), 1);
    EXPECT_EQ(count("reviews WHERE removed_at IS NOT NULL"), 1) << "missing from the list is not enough";
    EXPECT_THAT(events("r5"), testing::ElementsAre("discovered:full_sync", "removed:full_sync"));
    EXPECT_THAT(events("r6"), testing::ElementsAre("discovered:full_sync"));
    const auto detail = boost::json::parse(value<std::string>("SELECT last_full_sync::text FROM locations WHERE id = " + std::to_string(spa)));
    EXPECT_EQ(detail.at("listed").as_int64(), 8);
    EXPECT_EQ(detail.at("missing_from_list").as_int64(), 2);
    EXPECT_EQ(detail.at("removed").as_int64(), 1);
    EXPECT_EQ(detail.at("still_there").as_int64(), 1);

    // It comes back (Google restored it): the review is active again.
    gbp_.put(make_review(kAccount, kSpa, "r5", "FIVE", "Lovely", "2026-10-01T00:05:00Z", "2026-10-01T00:05:00Z", "Thank you!"));
    clock_.advance(1h);
    await(sync_->full_sync(spa));
    EXPECT_EQ(count("reviews WHERE removed_at IS NOT NULL"), 0);
    EXPECT_THAT(events("r5"), testing::ElementsAre("discovered:full_sync", "removed:full_sync", "restored:full_sync"));
}

TEST_F(SyncTest, AnEmptyListFromGoogleDoesNotWipeTheStore) {
    const auto spa = enabled_spa();
    seed_reviews(10);
    await(sync_->full_sync(spa));

    // Google answers with an empty list although every review still exists.
    for (int i = 1; i <= 10; ++i) gbp_.hidden_from_lists.push_back(std::format("r{}", i));
    clock_.advance(1h);
    await(sync_->full_sync(spa));
    EXPECT_EQ(count("reviews WHERE removed_at IS NULL"), 10);
    EXPECT_EQ(gbp_.get_calls, 10) << "each missing review was asked for by name";

    // And when the single-review call fails too, nothing is concluded.
    gbp_.fail_get = ApiError{ApiError::Kind::unavailable, 503, "HTTP 503"};
    clock_.advance(1h);
    await(sync_->full_sync(spa));
    EXPECT_EQ(count("reviews WHERE removed_at IS NULL"), 10);
    EXPECT_EQ(value<std::string>("SELECT last_full_sync->>'unchecked' FROM locations WHERE id = " + std::to_string(spa)), "10");
}

TEST_F(SyncTest, AFailedFullSyncIsRetriedAndShownOnTheLocation) {
    const auto spa = enabled_spa();
    seed_reviews(5);
    await(sync_->full_sync(spa));
    gbp_.fail_list = ApiError{ApiError::Kind::permission_denied, 403, "HTTP 403 PERMISSION_DENIED"};

    EXPECT_THROW(await(sync_->full_sync(spa)), std::runtime_error) << "throwing makes the job queue retry it";
    EXPECT_EQ(value<std::string>("SELECT last_sync_error FROM locations WHERE id = " + std::to_string(spa)),
              "HTTP 403 PERMISSION_DENIED");
    EXPECT_EQ(count("reviews WHERE removed_at IS NULL"), 5);
}

// ---- reviews: polling ------------------------------------------------------------

TEST_F(SyncTest, PollFindsANewReviewAndStopsAtTheFirstPageWithNothingNew) {
    const auto spa = enabled_spa();
    seed_reviews(120);
    await(sync_->full_sync(spa));
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 1) << "nothing new on the first page: one call";
    EXPECT_EQ(gbp_.last_batch_locations, std::vector<std::string>{std::string(kSpa)});

    gbp_.put(make_review(kAccount, kSpa, "new1", "ONE", "Cold food", "2026-11-10T11:58:00Z", "2026-11-10T11:58:00Z"));
    clock_.advance(2min);
    await(sync_->poll_reviews());

    EXPECT_EQ(gbp_.batch_calls, 3) << "page 1 had the new review, page 2 had nothing new, page 3 was not fetched";
    EXPECT_EQ(count("reviews"), 121);
    EXPECT_THAT(events("new1"), testing::ElementsAre("discovered:poll"));
    EXPECT_EQ(count("reviews WHERE google_review_id = 'new1' AND rating = 1 AND reply_text IS NULL"), 1);
    EXPECT_EQ(count("locations WHERE id = " + std::to_string(spa) + " AND reviews_polled_at = '" +
                    db::to_timestamptz(clock_.now()) + "'"),
              1);
}

TEST_F(SyncTest, ALocationIsPolledAgainAfterTheDefaultInterval) {
    const auto spa = enabled_spa();
    seed_reviews(3);
    await(sync_->full_sync(spa));
    await(sync_->poll_reviews());
    ASSERT_EQ(gbp_.batch_calls, 1);

    clock_.advance(60s);
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 1) << "not due yet: the default interval is two minutes";

    clock_.advance(61s);
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 2);
}

// One interval for every location, the engine's setting (D-037 point 5): after a poll and after a failed one.
TEST_F(SyncTest, ThePollIntervalOfTheSettingsDecidesWhenTheNextPollIsDue) {
    sync_.emplace(db(), clock_, gbp_, places_, queue(), jobs::SyncOptions{.review_poll_interval = 300s});
    const auto spa = enabled_spa();
    seed_reviews(3);
    await(sync_->full_sync(spa));
    await(sync_->poll_reviews());
    ASSERT_EQ(gbp_.batch_calls, 1);

    clock_.advance(280s);
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 1) << "not due yet: the interval is five minutes (and the poll takes ten seconds of grace)";
    clock_.advance(20s);
    gbp_.fail_batch = ApiError{ApiError::Kind::rate_limited, 429, "HTTP 429 RESOURCE_EXHAUSTED"};
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 2);
    EXPECT_EQ(count("locations WHERE id = " + std::to_string(spa) + " AND last_sync_error IS NOT NULL"), 1);

    gbp_.fail_batch.reset();
    clock_.advance(280s);
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 2) << "a failed poll waits the same interval";
    clock_.advance(20s);
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 3);
    EXPECT_EQ(count("locations WHERE id = " + std::to_string(spa) + " AND last_sync_error IS NULL"), 1);
}

TEST_F(SyncTest, OneBatchCallCoversEveryDueLocationOfAnAccount) {
    await(sync_->discover_locations());
    const auto spa = location_id(kSpa);
    const auto buffet = location_id(kBuffet);
    switch_location(spa, true);
    switch_location(buffet, true);
    seed_reviews(2);
    gbp_.put(make_review(kAccount, kBuffet, "b1", "THREE", "Fine", "2026-10-05T00:00:00Z", "2026-10-05T00:00:00Z"));
    await(sync_->full_sync(spa));
    await(sync_->full_sync(buffet));

    gbp_.put(make_review(kAccount, kBuffet, "b2", "FIVE", "Great", "2026-11-10T11:00:00Z", "2026-11-10T11:00:00Z"));
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 1);
    EXPECT_THAT(gbp_.last_batch_locations, testing::UnorderedElementsAre(std::string(kSpa), std::string(kBuffet)));
    EXPECT_EQ(count("reviews r JOIN locations l ON l.id = r.location_id WHERE l.google_location_id = '9002'"), 2);
}

TEST_F(SyncTest, PollNoticesAnEditAndAReplyPostedOutsideTheSystem) {
    const auto spa = enabled_spa();
    gbp_.put(make_review(kAccount, kSpa, "a", "FIVE", "Nice", "2026-11-01T10:00:00Z", "2026-11-01T10:00:00Z"));
    gbp_.put(make_review(kAccount, kSpa, "b", "FIVE", "Good", "2026-11-02T10:00:00Z", "2026-11-02T10:00:00Z"));
    await(sync_->full_sync(spa));

    // Someone replies to "a" in the GBP app: the review's updateTime doesn't move.
    gbp_.put(make_review(kAccount, kSpa, "a", "FIVE", "Nice", "2026-11-01T10:00:00Z", "2026-11-01T10:00:00Z",
                         "Thanks for coming!", "2026-11-10T09:00:00Z"));
    // The reviewer of "b" changes their mind.
    gbp_.put(make_review(kAccount, kSpa, "b", "TWO", "Actually, not good", "2026-11-02T10:00:00Z", "2026-11-10T10:00:00Z"));
    await(sync_->poll_reviews());

    EXPECT_THAT(events("a"), testing::ElementsAre("discovered:full_sync", "reply_added:poll"));
    EXPECT_THAT(events("b"), testing::ElementsAre("discovered:full_sync", "review_edited:poll"));
    EXPECT_EQ(count("reviews WHERE google_review_id = 'a' AND reply_text = 'Thanks for coming!' AND reply_origin = 'external'"), 1);
    EXPECT_EQ(count("reviews WHERE google_review_id = 'b' AND rating = 2 AND comment = 'Actually, not good'"), 1);
    EXPECT_EQ(value<std::string>("SELECT detail->'before'->>'comment' FROM review_events WHERE kind = 'review_edited'"), "Good");
}

TEST_F(SyncTest, AFailedPollIsRecordedAndTheNextOneClearsIt) {
    const auto spa = enabled_spa();
    seed_reviews(2);
    await(sync_->full_sync(spa));
    gbp_.fail_batch = ApiError{ApiError::Kind::rate_limited, 429, "HTTP 429 RESOURCE_EXHAUSTED"};
    await(sync_->poll_reviews());  // does not throw: the next tick tries again
    EXPECT_EQ(value<std::string>("SELECT last_sync_error FROM locations WHERE id = " + std::to_string(spa)),
              "HTTP 429 RESOURCE_EXHAUSTED");

    gbp_.fail_batch.reset();
    clock_.advance(2min);
    await(sync_->poll_reviews());
    EXPECT_EQ(count("locations WHERE id = " + std::to_string(spa) + " AND last_sync_error IS NULL"), 1);
}

TEST_F(SyncTest, OnlyLocationsThatAreSwitchedOnAndAccessibleAreSynced) {
    const auto spa = enabled_spa();
    seed_reviews(2);
    await(sync_->full_sync(spa));
    gbp_.put(make_review(kAccount, kBuffet, "b1", "FIVE", "x", "2026-10-05T00:00:00Z", "2026-10-05T00:00:00Z"));
    const auto buffet = value<std::int64_t>("SELECT id FROM locations WHERE google_location_id = '9002'");

    // Linked to a client, and never switched on: linking switches nothing on (D-102).
    link(kBuffet, make_client("Gangnam AYCE Buffet"));
    await(sync_->full_sync(buffet));
    EXPECT_EQ(count("reviews WHERE location_id = " + std::to_string(buffet)), 0);

    switch_location(spa, false);
    clock_.advance(1h);
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 0) << "a location that is switched off rests";
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync'"), 0);

    switch_location(spa, true);
    exec("UPDATE locations SET access_status = 'lost'");
    await(sync_->poll_reviews());
    EXPECT_EQ(gbp_.batch_calls, 0) << "so does a location we lost access to";
}

// ---- reviews: notifications ------------------------------------------------------

TEST_F(SyncTest, ANotifiedReviewIsFetchedAndStored) {
    const auto spa = enabled_spa();
    seed_reviews(1);
    await(sync_->full_sync(spa));
    gbp_.put(make_review(kAccount, kSpa, "fresh", "FOUR", "Just now", "2026-11-10T11:59:00Z", "2026-11-10T11:59:00Z"));

    await(sync_->ingest_notification("accounts/111/locations/9001/reviews/fresh"));
    await(sync_->ingest_notification("accounts/111/locations/9001/reviews/fresh"));
    EXPECT_THAT(events("fresh"), testing::ElementsAre("discovered:notification"));
}

TEST_F(SyncTest, ANotifiedReviewIsReadUnderTheLocationsStoredAccount) {
    const auto spa = enabled_spa();
    seed_reviews(1);
    await(sync_->full_sync(spa));
    gbp_.account_id = "222";  // the location moved; a late message still names the account it left
    await(sync_->discover_locations());

    await(sync_->ingest_notification("accounts/111/locations/9001/reviews/r1"));
    EXPECT_EQ(gbp_.last_get_account, "222");
}

TEST_F(SyncTest, ANotifiedReviewThatIsNotFoundMarksNothingAndQueuesOneFullSync) {
    const auto spa = enabled_spa();
    seed_reviews(2);
    await(sync_->full_sync(spa));
    // A post whose outcome is unknown: while it is open, nothing posts to r1 again.
    const auto r1 = value<std::int64_t>("SELECT id FROM reviews WHERE google_review_id = 'r1'");
    const auto analysis = stored(std::format(
        "INSERT INTO review_analyses (review_id, review_updated_at, status, language, script, sentiment, contains_complaint, "
        "manipulation_suspected, industry_key, prompt_version, created_at) "
        "VALUES ({}, now(), 'ok', 'en', 'Latn', 'positive', false, false, 'wellness', 'test', now()) RETURNING id",
        r1));
    const auto draft = stored(std::format(
        "INSERT INTO reply_drafts (review_id, analysis_id, review_updated_at, route, mode, text, generated_text, language, "
        "generation_ok, model, prompt_version, inputs, created_at, updated_at) VALUES ({}, {}, now(), 'approval_queue', "
        "'positive', 'Thank you.', 'Thank you.', 'en', true, 'test', 'test', '{{}}', now(), now()) RETURNING id",
        r1, analysis));
    exec(std::format("INSERT INTO reply_posts (review_id, draft_id, text, policy_version, status, started_at, updated_at) "
                     "VALUES ({}, {}, 'Thank you.', 'test', 'posting', now(), now())",
                     r1, draft));
    gbp_.remove(std::string(kSpa), "r1");

    await(sync_->ingest_notification("accounts/111/locations/9001/reviews/r1"));
    await(sync_->ingest_notification("accounts/111/locations/9001/reviews/r1"));
    EXPECT_THAT(events("r1"), testing::ElementsAre("discovered:full_sync")) << "a NOT_FOUND alone proves nothing";
    EXPECT_EQ(count("reply_posts WHERE status = 'posting'"), 1);
    EXPECT_EQ(count(std::format("jobs WHERE kind = 'reviews.full_sync' AND (payload->>'location_id')::bigint = {}", spa)), 1);
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.full_sync'"), 1);

    // Notified and gone before we ever saw it: nothing to store, and not an error.
    await(sync_->ingest_notification("accounts/111/locations/9001/reviews/never-seen"));
    EXPECT_EQ(count("reviews"), 2);

    // The full sync lists the location's reviews first, and decides.
    await(sync_->full_sync(spa));
    EXPECT_THAT(events("r1"), testing::ElementsAre("discovered:full_sync", "removed:full_sync"));
}

TEST_F(SyncTest, NotificationsForOtherLocationsOrWithBadNamesAreIgnored) {
    enabled_spa();
    gbp_.put(make_review(kAccount, kBuffet, "b1", "FIVE", "x", "2026-10-05T00:00:00Z", "2026-10-05T00:00:00Z"));
    await(sync_->ingest_notification("accounts/111/locations/9002/reviews/b1"));  // the buffet is switched off
    await(sync_->ingest_notification("not a review name"));
    EXPECT_EQ(gbp_.get_calls, 0);
    EXPECT_EQ(count("reviews"), 0);
}

TEST_F(SyncTest, ANotificationThatCannotBeFetchedIsRetried) {
    enabled_spa();
    gbp_.fail_get = ApiError{ApiError::Kind::unavailable, 503, "HTTP 503"};
    EXPECT_THROW(await(sync_->ingest_notification("accounts/111/locations/9001/reviews/x")), std::runtime_error);
}

TEST_F(SyncTest, PullingNotificationsEnqueuesEachReviewOnceAndAcknowledges) {
    enabled_spa();
    test::FakeSubscriber subscriber;
    subscriber.publish("m1", R"({"type": "NEW_REVIEW", "review": "accounts/111/locations/9001/reviews/n1", "location": "locations/9001"})");
    subscriber.publish("m2", R"({"type": "GOOGLE_UPDATE", "location": "locations/9001"})");
    subscriber.publish("m3", "not json at all");
    subscriber.publish("m4", R"({"type": "UPDATED_REVIEW", "review": "accounts/111/locations/9001/reviews/n1"})");

    await(sync_->pull_notifications(subscriber));
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.ingest_notification'"), 2);
    EXPECT_EQ(value<std::string>("SELECT payload->>'review' FROM jobs WHERE idempotency_key = 'm1'"),
              "accounts/111/locations/9001/reviews/n1");
    EXPECT_EQ(subscriber.acknowledged.size(), 4u) << "messages we don't act on are acknowledged too";
    EXPECT_TRUE(subscriber.waiting.empty());
    EXPECT_EQ(count("integration_status WHERE name = 'pubsub' AND last_error IS NULL AND last_message_at IS NOT NULL"), 1);

    // Pub/Sub delivers at least once: the same message again adds no job.
    subscriber.publish("m1", R"({"type": "NEW_REVIEW", "review": "accounts/111/locations/9001/reviews/n1"})");
    await(sync_->pull_notifications(subscriber));
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.ingest_notification'"), 2);
}

// Each sweep scans every pending review, so the syncs of one minute wake it once, whichever sync stored something.
TEST_F(SyncTest, WhatTheSyncsOfOneMinuteStoreWakesTheSweepOnce) {
    const auto spa = enabled_spa();
    const auto notify = [&](const std::string& id) {
        gbp_.put(make_review(kAccount, kSpa, id, "FIVE", "Lovely", "2026-11-10T11:59:00Z", "2026-11-10T11:59:00Z"));
        await(sync_->ingest_notification("accounts/111/locations/9001/reviews/" + id));
    };
    seed_reviews(1);
    await(sync_->full_sync(spa));
    notify("n1");
    notify("n2");
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.analyze_pending'"), 1);

    clock_.advance(1min);
    notify("n3");
    EXPECT_EQ(count("jobs WHERE kind = 'reviews.analyze_pending'"), 2);
}

TEST_F(SyncTest, AFailedPullShowsOnTheStatusAndDoesNotThrow) {
    test::FakeSubscriber subscriber;
    subscriber.fail_pull = ApiError{ApiError::Kind::unauthenticated, 400, "HTTP 400 invalid_grant: reauth related error"};
    await(sync_->pull_notifications(subscriber));
    EXPECT_EQ(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'pubsub'"),
              "HTTP 400 invalid_grant: reauth related error");

    subscriber.fail_pull.reset();
    await(sync_->pull_notifications(subscriber));
    EXPECT_EQ(count("integration_status WHERE name = 'pubsub' AND last_error IS NULL AND last_ok_at IS NOT NULL"), 1);
}

// ---- the whole path --------------------------------------------------------------

TEST_F(SyncTest, SchedulerQueueAndWorkersCarryANewReviewIntoTheStore) {
    jobs::Registry registry;
    test::FakeSubscriber subscriber;
    jobs::install(registry, *sync_, &subscriber);
    // A sync that stored something wakes the pipeline's sweep, which the engine always registers; it is not this test's subject.
    registry.add(std::string(jobs::kAnalyzePendingKind), [](const jobs::Job&) -> boost::asio::awaitable<void> { co_return; });
    jobs::Scheduler scheduler(io_.get_executor(), queue(), registry.recurring(), {});
    jobs::Worker worker(io_.get_executor(), queue(), registry, {.id = "test-worker"});
    const auto run_all = [&] {
        await(scheduler.tick());
        while (await(worker.run_once())) {
        }
    };

    run_all();  // discovery finds the locations
    switch_location(location_id(kSpa), true);
    seed_reviews(3);
    clock_.advance(1min);
    run_all();  // the poll job queues the full sync, which the worker runs next
    EXPECT_EQ(count("reviews"), 3);

    // A review is written on Google and announced through Pub/Sub at once...
    gbp_.put(make_review(kAccount, kSpa, "late", "FIVE", "Wonderful", "2026-11-10T12:01:30Z", "2026-11-10T12:01:30Z"));
    subscriber.publish("m9", R"({"type": "NEW_REVIEW", "review": "accounts/111/locations/9001/reviews/late"})");
    clock_.advance(30s);
    run_all();
    EXPECT_THAT(events("late"), testing::ElementsAre("discovered:notification"));

    // ...and one that is never announced is found by polling within the interval.
    gbp_.put(make_review(kAccount, kSpa, "quiet", "FOUR", "Good", "2026-11-10T12:02:00Z", "2026-11-10T12:02:00Z"));
    clock_.advance(3min);
    run_all();
    EXPECT_THAT(events("quiet"), testing::ElementsAre("discovered:poll"));
    EXPECT_EQ(count("jobs WHERE status = 'failed'"), 0);
}
