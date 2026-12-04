// Local posts over a real PostgreSQL (FR-14, D-088): what the table holds
// and refuses, and how the API shows a post.

#include "api_fixture.hpp"
#include "db/repo_local_posts.hpp"
#include "domain/video_info.hpp"
#include "video_bytes.hpp"

#include <gmock/gmock.h>

#include <functional>

using namespace poni;
using namespace std::chrono_literals;

namespace {

class LocalPosts : public test::ApiTest {
protected:
    void SetUp() override {
        api_public_store_ = &store_;
        ApiTest::SetUp();
        browser_ = sign_in();
        spa_and_buffet();
        user_ = value<std::int64_t>("SELECT id FROM users WHERE email = 'staff@heyponi.com'");
    }

    test::FakeStore store_{"https://storage.googleapis.com/poni-public-test/"};



    std::int64_t draft(std::int64_t location, const std::string& summary) {
        return insert_local_post(location, "origin, status, content, created_by",
                                 std::format("'system', 'draft', {}, {}", test::content_sql(test::standard(summary)), user_));
    }

    // Whether the table takes the row.
    bool accepted(const std::string& columns, const std::string& values) {
        try {
            insert_local_post(spa_, columns, values);
            return true;
        } catch (const pqxx::check_violation&) {
            return false;
        }
    }

    // A post of the spa in `status`, with what the table requires of that status.
    std::int64_t in_status(const std::string& status, const std::string& summary = "A post.") {
        const auto content = test::content_sql(test::standard(summary));
        const auto who = std::to_string(user_);
        if (status == "draft" || status == "rejected") {
            return insert_local_post(spa_, "origin, status, content, created_by, decided_by",
                                     std::format("'system', '{}', {}, {}, {}", status, content, who, status == "rejected" ? who : "NULL"));
        }
        if (status == "approved" || status == "sending" || status == "unknown" || status == "failed") {
            return insert_local_post(spa_, "origin, status, content, created_by, decided_by, approved_content, send_started_at",
                                     std::format("'system', '{}', {}, {}, {}, {}, '2026-11-01T00:00:00Z'", status, content, who, who, content));
        }
        return insert_local_post(spa_, "origin, status, content, created_by, decided_by, approved_content, google_resource_name, google_state, sent_at",
                                 std::format("'system', '{}', {}, {}, {}, {}, 'accounts/111/locations/9001/localPosts/{}', 'live', "
                                             "'2026-11-01T00:00:00Z'",
                                             status, content, who, who, content, ++google_ids_));
    }
    int google_ids_ = 500;
    std::string status_of(std::int64_t id) { return value<std::string>(std::format("SELECT status FROM local_posts WHERE id = {}", id)); }

    std::vector<std::int64_t> ids(const std::string& query) {
        std::vector<std::int64_t> out;
        for (const auto& item : read("/api/local-posts" + query).at("items").as_array()) out.push_back(item.at("id").as_int64());
        return out;
    }

};

}  // namespace

// ---- reading -------------------------------------------------------------------------

TEST_F(LocalPosts, ADraftIsShownWithItsContentAndItsAuthor) {
    const auto id = draft(spa_, "Fall specials start Monday.");
    const auto post = read("/api/local-posts/" + std::to_string(id));
    EXPECT_EQ(post.at("location_id").as_int64(), spa_);
    EXPECT_EQ(post.at("location_title").as_string(), "LU DREAM SPA - Chelsea");
    EXPECT_EQ(post.at("client_id").as_int64(), spa_client_);
    EXPECT_EQ(post.at("client_name").as_string(), "LU DREAM SPA");
    EXPECT_EQ(post.at("origin").as_string(), "system");
    EXPECT_EQ(post.at("status").as_string(), "draft");
    EXPECT_EQ(post.at("topic_type").as_string(), "standard");
    EXPECT_EQ(post.at("summary").as_string(), "Fall specials start Monday.");
    EXPECT_EQ(post.at("language_code").as_string(), "en");
    EXPECT_EQ(post.at("created_by").as_string(), "staff@heyponi.com");
    for (const auto* nothing : {"status_reason", "google_state", "google_resource_name", "search_url", "call_to_action", "event", "offer",
                                "scheduled_time", "edit", "edited_by", "decided_by", "decided_at", "sent_at",
                                "removal_requested_by", "removal_requested_at", "removed_at", "google_created_at", "synced_at"}) {
        EXPECT_TRUE(post.at(nothing).is_null()) << nothing;
    }
    EXPECT_TRUE(post.at("media_ids").as_array().empty());
    EXPECT_TRUE(post.at("media").as_array().empty());
    EXPECT_TRUE(post.at("checks").as_array().empty());

    EXPECT_EQ(get("/api/local-posts/999999", browser_).status, 404u);
    EXPECT_EQ(get("/api/local-posts/x", browser_).status, 404u);
    EXPECT_EQ(get("/api/local-posts/" + std::to_string(id)).status, 401u) << "nobody reads a post without signing in";
    EXPECT_EQ(get("/api/local-posts").status, 401u);
}

TEST_F(LocalPosts, AnOfferCarriesItsEventItsRepeatAndItsThreeOfferFields) {
    auto content = test::standard("Ten percent off lunch.");
    content.topic_type = "offer";
    content.event = domain::LocalPostEvent{.title = "Lunch week",
                                           .schedule = {"2026-12-19", "11:00", "2026-12-26", "15:30"},
                                           .recurrence = domain::LocalPostRecurrence{"weekly", "2027-01-31T00:00:00.000000Z"}};
    content.offer = domain::LocalPostOffer{.coupon_code = "LUNCH10", .redeem_online_url = std::nullopt, .terms_conditions = "Dine-in only."};
    content.scheduled_time = "2026-12-18T17:00:00.000000Z";
    const auto id = insert_local_post(buffet_, "origin, status, content, created_by",
                                      std::format("'system', 'draft', {}, {}", test::content_sql(content), user_));
    const auto post = read("/api/local-posts/" + std::to_string(id));
    EXPECT_EQ(post.at("topic_type").as_string(), "offer");
    const auto& event = post.at("event").as_object();
    EXPECT_EQ(event.at("title").as_string(), "Lunch week");
    EXPECT_EQ(event.at("schedule").at("start_date").as_string(), "2026-12-19");
    EXPECT_EQ(event.at("schedule").at("start_time").as_string(), "11:00");
    EXPECT_EQ(event.at("schedule").at("end_date").as_string(), "2026-12-26");
    EXPECT_EQ(event.at("schedule").at("end_time").as_string(), "15:30");
    EXPECT_EQ(event.at("recurrence").at("frequency").as_string(), "weekly");
    EXPECT_EQ(event.at("recurrence").at("until").as_string(), "2027-01-31T00:00:00.000000Z");
    const auto& offer = post.at("offer").as_object();
    EXPECT_EQ(offer.at("coupon_code").as_string(), "LUNCH10");
    EXPECT_TRUE(offer.at("redeem_online_url").is_null()) << "an offer has all three fields, set or not";
    EXPECT_EQ(offer.at("terms_conditions").as_string(), "Dine-in only.");
    EXPECT_EQ(post.at("scheduled_time").as_string(), "2026-12-18T17:00:00.000000Z");
    EXPECT_TRUE(post.at("call_to_action").is_null());
}

TEST_F(LocalPosts, APostMadeAtGoogleShowsWhatGoogleHasIncludingSeveralPhotos) {
    auto content = test::standard("Now open late on Fridays.");
    content.call_to_action = domain::LocalPostCallToAction{.action_type = "call", .url = std::nullopt};
    const auto id = insert_local_post(
        buffet_,
        "origin, status, content, google_resource_name, google_state, search_url, google_media, "
        "google_created_at, google_updated_at, synced_at, raw",
        "'google', 'sent', " + test::content_sql(content) +
            R"(, 'accounts/111/locations/9002/localPosts/777', 'live', 'https://local.google.com/place?id=1&use=posts',
           '[{"format": "photo", "url": "https://lh3.googleusercontent.com/p/a"},
             {"format": "photo", "url": "https://lh3.googleusercontent.com/p/b"},
             {"format": "photo", "url": "https://lh3.googleusercontent.com/p/c"}]',
           '2026-11-04T03:16:22Z', '2026-11-04T03:16:47Z', '2026-11-19T10:00:00Z', '{"state": "LIVE"}')");
    const auto post = read("/api/local-posts/" + std::to_string(id));
    EXPECT_EQ(post.at("origin").as_string(), "google");
    EXPECT_EQ(post.at("status").as_string(), "sent");
    EXPECT_EQ(post.at("google_state").as_string(), "live");
    EXPECT_EQ(post.at("google_resource_name").as_string(), "accounts/111/locations/9002/localPosts/777");
    EXPECT_TRUE(post.at("created_by").is_null());
    EXPECT_EQ(post.at("call_to_action").at("action_type").as_string(), "call");
    EXPECT_TRUE(post.at("call_to_action").at("url").is_null());
    ASSERT_EQ(post.at("media").as_array().size(), 3u) << "Google's own interface allows several photos";
    EXPECT_EQ(post.at("media").as_array()[2].at("url").as_string(), "https://lh3.googleusercontent.com/p/c");
    EXPECT_TRUE(post.at("media_ids").as_array().empty());
    EXPECT_FALSE(post.as_object().contains("raw")) << "the payload stays in the database";
}

TEST_F(LocalPosts, ADraftsUploadedPhotoIsShownFromThePublicBucket) {
    const auto media = insert_upload({});
    auto content = test::standard("New room.");
    content.media_ids = {media};
    const auto id = insert_local_post(spa_, "origin, status, content", "'system', 'draft', " + test::content_sql(content));
    const auto post = read("/api/local-posts/" + std::to_string(id));
    EXPECT_EQ(post.at("media_ids"), boost::json::value(boost::json::array{media}));
    ASSERT_EQ(post.at("media").as_array().size(), 1u);
    EXPECT_EQ(post.at("media").as_array()[0].at("format").as_string(), "photo");
    EXPECT_EQ(post.at("media").as_array()[0].at("url").as_string(), "https://storage.googleapis.com/poni-public-test/p/abc123.jpg");
}

TEST_F(LocalPosts, TheListIsNewestFirstAndFiltersByLocationAndState) {
    const auto old_google = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state, google_created_at",
                                              "'google', 'sent', " + test::content_sql(test::standard("Summer night.")) +
                                                  ", 'accounts/111/locations/9002/localPosts/1', 'live', '2026-08-28T22:40:31Z'");
    const auto spa_draft = draft(spa_, "First.");
    clock_.advance(1min);
    const auto buffet_draft = draft(buffet_, "Second.");
    // Found by a later sync, but older at Google than both drafts: it sorts by Google's time.
    EXPECT_EQ(ids(""), (std::vector<std::int64_t>{buffet_draft, spa_draft, old_google}));
    EXPECT_EQ(read("/api/local-posts").at("total").as_int64(), 3);

    EXPECT_EQ(ids("?location_id=" + std::to_string(buffet_)), (std::vector<std::int64_t>{buffet_draft, old_google}));
    EXPECT_EQ(ids("?location_id=" + std::to_string(spa_)), (std::vector<std::int64_t>{spa_draft}));
    EXPECT_EQ(ids("?status=draft"), (std::vector<std::int64_t>{buffet_draft, spa_draft}));
    EXPECT_EQ(ids("?status=draft&location_id=" + std::to_string(spa_)), (std::vector<std::int64_t>{spa_draft}));
    EXPECT_EQ(ids("?per_page=1&page=2"), (std::vector<std::int64_t>{spa_draft}));
    EXPECT_EQ(read("/api/local-posts?per_page=1&page=2").at("total").as_int64(), 3);

    for (const auto* bad : {"?status=posted", "?location_id=x", "?per_page=0"}) {
        EXPECT_EQ(get(std::string("/api/local-posts") + bad, browser_).status, 400u) << bad;
    }
}

TEST_F(LocalPosts, APostOfALocationThatWasUnlinkedIsStillShown) {
    const auto id = draft(spa_, "Still here.");
    exec(std::format("UPDATE locations SET client_id = NULL WHERE id = {}", spa_));
    const auto post = read("/api/local-posts/" + std::to_string(id));
    EXPECT_TRUE(post.at("client_id").is_null());
    EXPECT_TRUE(post.at("client_name").is_null());
    EXPECT_EQ(read("/api/local-posts").at("total").as_int64(), 1);
}

// ---- writing, editing, approving and rejecting a draft ------------------------------------

namespace {

constexpr const char* kStandard = R"({"topic_type": "standard", "summary": "Fall specials start Monday.", "language_code": "en",
    "call_to_action": {"action_type": "learn_more", "url": "https://example.com/fall"}, "event": null, "offer": null,
    "media_ids": [], "scheduled_time": "2026-12-19T17:00:00Z"})";

// The content fields of a post as the API returned it: what a person approves.
std::string content_of(const boost::json::value& post) {
    boost::json::object content;
    for (const auto* field : {"topic_type", "summary", "language_code", "call_to_action", "event", "offer", "media_ids", "scheduled_time"}) {
        content[field] = post.at(field);
    }
    return boost::json::serialize(content);
}

}  // namespace

TEST_F(LocalPosts, ADraftIsWrittenEditedAndApprovedThroughTheApi) {
    exec("UPDATE system_settings SET posting_enabled = true");
    const auto created = post(std::format("/api/locations/{}/local-posts", spa_), kStandard);
    ASSERT_EQ(created.status, 201u) << created.body;
    const auto id = json(created).at("id").as_int64();
    const auto target = std::format("/api/local-posts/{}", id);
    EXPECT_EQ(json(created).at("status").as_string(), "draft");
    EXPECT_EQ(json(created).at("origin").as_string(), "system");
    EXPECT_EQ(json(created).at("created_by").as_string(), "staff@heyponi.com");
    EXPECT_EQ(json(created).at("scheduled_time").as_string(), "2026-12-19T17:00:00.000000Z");
    EXPECT_EQ(json(created).at("checks").as_array().size(), 12u);
    for (const auto& check : json(created).at("checks").as_array()) EXPECT_TRUE(check.at("passed").as_bool()) << check.at("name").as_string();

    // An edit replaces the whole content; a failed check is saved with it and says what was found.
    auto with_phone = boost::json::parse(kStandard).as_object();
    with_phone["summary"] = "Call (212) 555-0100 to book.";
    const auto edited = put(target + "/content", boost::json::serialize(with_phone), if_match(etag(target, browser_)));
    ASSERT_EQ(edited.status, 200u) << edited.body;
    EXPECT_EQ(json(edited).at("edited_by").as_string(), "staff@heyponi.com");
    bool phone_failed = false;
    for (const auto& check : json(edited).at("checks").as_array()) {
        if (check.at("name").as_string() == "no_phone") phone_failed = !check.at("passed").as_bool() && !check.at("detail").as_string().empty();
    }
    EXPECT_TRUE(phone_failed);
    const auto blocked = post(target + "/approve", content_of(json(edited)));
    EXPECT_EQ(blocked.status, 409u);
    EXPECT_EQ(error_code(blocked), "checks_failed");

    // Fixed; then the approval carries the content the person read.
    const auto fixed = put(target + "/content", kStandard, if_match(etag(target, browser_)));
    ASSERT_EQ(fixed.status, 200u);
    const auto stale = post(target + "/approve", boost::json::serialize(with_phone));
    EXPECT_EQ(stale.status, 409u);
    EXPECT_EQ(error_code(stale), "local_post_changed");
    const auto approved = post(target + "/approve", content_of(json(fixed)));
    ASSERT_EQ(approved.status, 202u) << approved.body;
    EXPECT_EQ(json(approved).at("status").as_string(), "approved");
    EXPECT_EQ(json(approved).at("decided_by").as_string(), "staff@heyponi.com");
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.publish'"), 1);

    EXPECT_EQ(error_code(put(target + "/content", kStandard, if_match(etag(target, browser_)))), "local_post_not_open");
    EXPECT_EQ(error_code(post(target + "/reject", "")), "local_post_not_open");

    // The post's page shows who did what, newest first.
    const auto log = read(std::format("/api/audit-log?object_type=local_post&object_id={}", id)).at("items").as_array();
    ASSERT_EQ(log.size(), 4u);
    EXPECT_EQ(log[0].at("action").as_string(), "local_post.approve");
    EXPECT_EQ(log[0].at("after").at("content").at("summary").as_string(), "Fall specials start Monday.") << "what was approved is kept";
    EXPECT_EQ(log[3].at("action").as_string(), "local_post.create");
    EXPECT_EQ(log[1].at("actor").as_string(), "staff@heyponi.com");
}

TEST_F(LocalPosts, ADraftIsSavedAndDeletedOnlyAgainstItsCurrentEtag) {
    const auto id = json(post(std::format("/api/locations/{}/local-posts", spa_), kStandard)).at("id").as_int64();
    const auto target = std::format("/api/local-posts/{}", id);
    const auto read_tag = etag(target, browser_);
    auto changed_content = boost::json::parse(kStandard).as_object();
    changed_content["summary"] = "Fall specials start Tuesday.";

    EXPECT_EQ(error_code(put(target + "/content", kStandard)), "precondition_required");
    EXPECT_EQ(error_code(del(target)), "precondition_required");
    EXPECT_EQ(put(target + "/content", kStandard, if_match(read_tag)).status, 200u) << "a save that changes nothing";
    EXPECT_EQ(etag(target, browser_), read_tag);
    const auto saved = put(target + "/content", boost::json::serialize(changed_content), if_match(read_tag));
    ASSERT_EQ(saved.status, 200u) << saved.body;
    EXPECT_NE(header(saved, "ETag"), read_tag);
    EXPECT_EQ(header(saved, "ETag"), etag(target, browser_));

    const auto stale = put(target + "/content", kStandard, if_match(read_tag));
    EXPECT_EQ(stale.status, 412u);
    EXPECT_EQ(error_code(stale), "precondition_failed");
    EXPECT_EQ(error_code(del(target, if_match(read_tag))), "precondition_failed") << "a delete by someone who has not seen the save";
    EXPECT_EQ(read(target).at("summary").as_string(), "Fall specials start Tuesday.");
    EXPECT_EQ(count("audit_log WHERE action IN ('local_post.edit', 'local_post.delete')"), 1);
    EXPECT_EQ(del(target, if_match(header(saved, "ETag"))).status, 204u);
}

TEST_F(LocalPosts, ADraftIsRejectedWithOrWithoutAReason) {
    const auto first = json(post(std::format("/api/locations/{}/local-posts", spa_), kStandard)).at("id").as_int64();
    const auto second = json(post(std::format("/api/locations/{}/local-posts", spa_), kStandard)).at("id").as_int64();
    const auto rejected = post(std::format("/api/local-posts/{}/reject", first), R"({"reason": "Wrong week."})");
    ASSERT_EQ(rejected.status, 200u) << rejected.body;
    EXPECT_EQ(json(rejected).at("status").as_string(), "rejected");
    EXPECT_EQ(json(rejected).at("status_reason").as_string(), "Wrong week.");
    const auto silent = post(std::format("/api/local-posts/{}/reject", second), "");
    ASSERT_EQ(silent.status, 200u) << silent.body;
    EXPECT_TRUE(json(silent).at("status_reason").is_null());
    EXPECT_EQ(post(std::format("/api/local-posts/{}/reject", second), R"({"reason": 5})").status, 400u);
    EXPECT_EQ(post("/api/local-posts/999999/reject", "").status, 404u);
}

TEST_F(LocalPosts, WhatIsNotAPostIsRefusedWithAMessageThatSaysWhy) {
    const auto target = std::format("/api/locations/{}/local-posts", spa_);
    const auto refused = [&](std::string body) {
        const auto response = post(target, std::move(body));
        EXPECT_EQ(response.status, 400u) << response.body;
        return response.status == 400 ? std::string(json(response).at("error").at("message").as_string()) : std::string{};
    };
    // The content travels whole (D-092): kStandard with these members in place of its own.
    const auto with = [&](std::string_view members) {
        auto content = boost::json::parse(kStandard).as_object();
        for (const auto& member : boost::json::parse(members).as_object()) content[member.key()] = member.value();
        return refused(boost::json::serialize(content));
    };
    EXPECT_THAT(refused("[]"), testing::HasSubstr("JSON object"));
    EXPECT_THAT(refused(R"({"summary": "No kind.", "language_code": "en"})"), testing::HasSubstr("topic_type"));
    EXPECT_THAT(with(R"({"topic_type": "alert"})"), testing::HasSubstr("topic_type"));
    EXPECT_THAT(with(R"({"topic_type": "event", "event": {"title": "No dates"}})"), testing::HasSubstr("event.schedule"));
    EXPECT_THAT(with(R"({"scheduled_time": "next Friday"})"), testing::HasSubstr("scheduled_time"));
    EXPECT_THAT(with(R"({"media_ids": [42]})"), testing::HasSubstr("media_ids"));
    // At most ten photos and videos, each once (D-101).
    const auto one = insert_upload({});
    EXPECT_THAT(with(std::format(R"({{"media_ids": [{0}, {0}]}})", one)), testing::HasSubstr("twice"));
    EXPECT_THAT(with(R"({"media_ids": [1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11]})"), testing::HasSubstr("at most 10"));
    EXPECT_THAT(with(R"({"media_ids": null})"), testing::HasSubstr("media_ids")) << "none is an empty list";
    EXPECT_EQ(count("local_posts"), 0);

    EXPECT_EQ(post("/api/locations/999999/local-posts", kStandard).status, 404u);
    EXPECT_EQ(call(verb::post, target, {}, kStandard).status, 401u);
    EXPECT_EQ(put("/api/local-posts/999999/content", kStandard).status, 404u);
    EXPECT_EQ(post("/api/local-posts/999999/approve", kStandard).status, 404u);
}

TEST_F(LocalPosts, WithPostingSwitchedOffAnApprovalIsRefusedAndSaysSo) {
    const auto id = json(post(std::format("/api/locations/{}/local-posts", spa_), kStandard)).at("id").as_int64();
    const auto shown = read(std::format("/api/local-posts/{}", id));
    const auto refused = post(std::format("/api/local-posts/{}/approve", id), content_of(shown));
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "posting_disabled") << "posting is off after installation, for posts as for replies";
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.publish'"), 0);
    EXPECT_EQ(count("audit_log WHERE action = 'local_post.approve'"), 0) << "a refused request leaves no entry";
}

// ---- a post's photo (D-088 point 9) ---------------------------------------------------------

namespace {

// The first bytes of a PNG of that size, padded to `bytes`: enough for the engine, which reads what a file is
// from its header and stores the rest untouched.
std::string png(unsigned width, unsigned height, std::size_t bytes = 12 * 1024) {
    const auto be32 = [](unsigned n) {
        return std::string{static_cast<char>(n >> 24), static_cast<char>((n >> 16) & 0xFF), static_cast<char>((n >> 8) & 0xFF),
                           static_cast<char>(n & 0xFF)};
    };
    std::string out = "\x89PNG\r\n\x1a\n" + be32(13) + "IHDR" + be32(width) + be32(height) + std::string("\x08\x02\x00\x00\x00", 5);
    // A phone writes where and when into the file; whatever follows the header stays as it is.
    out += "GPS 40.7421,-73.9911";
    out.resize(std::max(bytes, out.size()), 'x');
    return out;
}

class LocalPostMedia : public LocalPosts {
protected:

    http::Response upload(const std::string& bytes, const test::Browser& browser) {
        return call(verb::post, "/api/local-post-media", browser, bytes, {{"content-type", "image/png"}});
    }
    http::Response upload(const std::string& bytes) { return upload(bytes, browser_); }
    // What the server asks before it reads the body of this route, with the real sign-in: the status of a
    // refusal, or nothing when the body may be read. Decided from the headers alone.
    std::optional<unsigned> before_body(std::map<std::string, std::string> headers) {
        http::Request request;
        request.method = verb::post;
        request.path = "/api/local-post-media";
        request.remote_ip = "203.0.113.10";
        request.headers["content-type"] = "video/mp4";
        for (auto& [name, value] : headers) request.headers[name] = std::move(value);
        const auto refused = await(router_->refuse_before_body(std::move(request)));
        return refused ? std::optional<unsigned>(refused->status) : std::nullopt;
    }
    std::optional<unsigned> before_body(const test::Browser& browser) {
        std::map<std::string, std::string> headers;
        if (!browser.cookie.empty()) headers["cookie"] = browser.cookie;
        if (!browser.csrf.empty()) headers["x-csrf-token"] = browser.csrf;
        return before_body(std::move(headers));
    }
    // A column of the uploaded file's row, as text; empty for NULL.
    std::string media_value(const boost::json::value& media, const std::string& column) {
        return value<std::string>(std::format("SELECT coalesce({}::text, '') FROM local_post_media WHERE id = {}", column, media.at("id").as_int64()));
    }
};

}  // namespace

TEST_F(LocalPostMedia, APhotoGoesIntoThePublicBucketExactlyAsItWasUploaded) {
    const auto bytes = png(1200, 900, 300 * 1024);
    const auto response = upload(bytes);
    ASSERT_EQ(response.status, 201u) << response.body;
    const auto media = json(response);
    EXPECT_EQ(media.at("format").as_string(), "photo");
    EXPECT_EQ(media_value(media, "content_type"), "image/png");
    EXPECT_EQ(media.at("bytes").as_int64(), 300 * 1024);
    EXPECT_EQ(media.at("width").as_int64(), 1200);
    EXPECT_EQ(media.at("height").as_int64(), 900);
    EXPECT_EQ(media.at("created_by").as_string(), "staff@heyponi.com");

    ASSERT_EQ(store_.objects.size(), 1u);
    const auto& [name, object] = *store_.objects.begin();
    EXPECT_THAT(name, testing::MatchesRegex("p/[A-Za-z0-9_-]{43}\\.png")) << "32 random bytes: a name nobody can guess";
    EXPECT_EQ(object.bytes(), bytes) << "nothing is resized, converted or stripped";
    EXPECT_TRUE(object.body.empty()) << "the file goes to the bucket from disk";
    EXPECT_EQ(object.content_type, "image/png");
    EXPECT_EQ(media.at("url").as_string(), "https://storage.googleapis.com/poni-public-test/" + name);
    EXPECT_EQ(count("local_post_media"), 1);
    EXPECT_EQ(count("audit_log WHERE action = 'local_post_media.upload'"), 1);
    EXPECT_EQ(count(std::format("audit_log WHERE after::text LIKE '%{}%'", name.substr(2, 43))), 0) << "the name is in no audit entry";

    // Two uploads of the same file are two objects.
    ASSERT_EQ(upload(bytes).status, 201u);
    EXPECT_EQ(store_.objects.size(), 2u);

    // A draft takes the upload by its id, and shows it from the bucket.
    auto content = boost::json::parse(kStandard).as_object();
    content["media_ids"] = boost::json::array{media.at("id")};
    const auto created = post(std::format("/api/locations/{}/local-posts", spa_), boost::json::serialize(content));
    ASSERT_EQ(created.status, 201u) << created.body;
    EXPECT_EQ(json(created).at("media").as_array()[0].at("url"), media.at("url"));
    for (const auto& check : json(created).at("checks").as_array()) EXPECT_TRUE(check.at("passed").as_bool()) << check.at("name").as_string();
}

TEST_F(LocalPostMedia, WhatGoogleWouldNotTakeIsRefusedAndNothingIsStored) {
    const auto refused = [&](const std::string& bytes) {
        const auto response = upload(bytes);
        EXPECT_EQ(response.status, 400u) << response.body;
        return response.status == 400 ? std::string(json(response).at("error").at("message").as_string()) : std::string{};
    };
    EXPECT_THAT(refused(std::string("GIF89a") + std::string(20000, 'x')), testing::HasSubstr("neither a JPG or PNG photo nor an MP4"));
    EXPECT_THAT(refused("<svg xmlns='http://www.w3.org/2000/svg'><script>alert(1)</script></svg>" + std::string(20000, ' ')),
                testing::HasSubstr("neither a JPG or PNG photo"))
        << "what a file is comes from its bytes, not from the Content-Type it was sent with";
    EXPECT_THAT(refused(""), testing::HasSubstr("neither a JPG or PNG photo"));
    EXPECT_THAT(refused(png(1200, 900, 5 * 1024)), testing::HasSubstr("10 KB"));
    EXPECT_THAT(refused(png(1200, 900, 5 * 1024 * 1024 + 1)), testing::HasSubstr("5 MB"));
    EXPECT_THAT(refused(png(1200, 249)), testing::HasSubstr("at least 250"));
    EXPECT_EQ(store_.puts, 0);
    EXPECT_EQ(count("local_post_media"), 0);

    EXPECT_EQ(upload(png(1200, 900), {}).status, 401u);
    EXPECT_EQ(upload(png(1200, 900), {.cookie = browser_.cookie, .csrf = ""}).status, 403u);
    EXPECT_EQ(store_.puts, 0);
}

// ---- a post's video (D-101 point 6) ---------------------------------------------------------------------

TEST_F(LocalPostMedia, AVideoGoesIntoThePublicBucketExactlyAsItWasUploaded) {
    // As a phone writes it: the movie box at the end, a sound track first, upright. The upload says
    // "image/png" (this fixture always does): what the file is comes from its bytes.
    const auto bytes = test::video_file(
        {.width = 1080, .height = 1920, .timescale = 600, .duration = 7500, .movie_box_last = true, .sound_track_first = true, .bytes = 2 * 1024 * 1024});
    const auto response = upload(bytes);
    ASSERT_EQ(response.status, 201u) << response.body;
    const auto media = json(response);
    EXPECT_EQ(media.at("format").as_string(), "video");
    EXPECT_EQ(media_value(media, "content_type"), "video/mp4");
    EXPECT_EQ(media.at("bytes").as_int64(), 2 * 1024 * 1024);
    EXPECT_EQ(media.at("width").as_int64(), 1080);
    EXPECT_EQ(media.at("height").as_int64(), 1920);
    EXPECT_EQ(media_value(media, "duration_ms"), "12500");

    ASSERT_EQ(store_.objects.size(), 1u);
    const auto& [name, object] = *store_.objects.begin();
    EXPECT_THAT(name, testing::MatchesRegex("p/[A-Za-z0-9_-]{43}\\.mp4"));
    EXPECT_EQ(object.bytes(), bytes) << "nothing is converted, cut or stripped";
    EXPECT_EQ(object.content_type, "video/mp4");
    EXPECT_EQ(value<std::string>("SELECT format || ' ' || duration_ms FROM local_post_media"), "video 12500");
    EXPECT_EQ(value<std::string>("SELECT after->>'duration_ms' FROM audit_log WHERE action = 'local_post_media.upload'"), "12500");

    // A QuickTime file keeps its own name and type.
    const auto quicktime = upload(test::video_file({.brand = "qt  "}));
    ASSERT_EQ(quicktime.status, 201u) << quicktime.body;
    EXPECT_EQ(media_value(json(quicktime), "content_type"), "video/quicktime");
    EXPECT_THAT(std::string(json(quicktime).at("url").as_string()), testing::EndsWith(".mov"));

    // A photo has no length.
    EXPECT_EQ(media_value(json(upload(png(1200, 900))), "duration_ms"), "");

    // A draft takes the video by its id, as it takes a photo, and shows it as a video.
    auto content = boost::json::parse(kStandard).as_object();
    content["media_ids"] = boost::json::array{media.at("id")};
    const auto created = post(std::format("/api/locations/{}/local-posts", spa_), boost::json::serialize(content));
    ASSERT_EQ(created.status, 201u) << created.body;
    EXPECT_EQ(json(created).at("media").as_array()[0].at("format").as_string(), "video");
    EXPECT_EQ(json(created).at("media").as_array()[0].at("url"), media.at("url"));
    for (const auto& check : json(created).at("checks").as_array()) EXPECT_TRUE(check.at("passed").as_bool()) << check.at("name").as_string();
}

TEST_F(LocalPostMedia, AVideoGoogleWouldNotTakeIsRefusedAndNothingIsStored) {
    const auto refused = [&](const std::string& bytes) {
        const auto response = upload(bytes);
        EXPECT_EQ(response.status, 400u) << response.body;
        return response.status == 400 ? std::string(json(response).at("error").at("message").as_string()) : std::string{};
    };
    EXPECT_THAT(refused(test::video_file({.duration = 31 * 600})), testing::HasSubstr("runs 31.0 seconds"));
    EXPECT_THAT(refused(test::video_file({.width = 960, .height = 540})), testing::HasSubstr("at least 720"));
    EXPECT_THAT(refused(test::video_file({.handler = "soun"})), testing::HasSubstr("not an MP4 or QuickTime video")) << "sound only";
    EXPECT_THAT(refused(test::video_file({.duration = 0})), testing::HasSubstr("length and size can be read"));
    EXPECT_THAT(refused(test::video_file().substr(0, 40)), testing::HasSubstr("not an MP4 or QuickTime video")) << "cut off";
    // A still image in a video's format (a phone's HEIC photo) is neither, and the person is told what it is.
    EXPECT_THAT(refused(std::string("\0\0\0\x18", 4) + "ftypheic" + std::string(12, '\0') + std::string(20000, 'x')),
                testing::HasSubstr("HEIC or AVIF picture"));
    EXPECT_THAT(refused(test::video_file({.fragmented = true})), testing::HasSubstr("length and size can be read"));
    // A JPEG's first bytes with a video's mark after them is neither a photo nor a video.
    EXPECT_THAT(refused(std::string("\xFF\xD8\xFF\xE0", 4) + "ftypisom" + std::string(20000, 'x')), testing::HasSubstr("not an MP4 or QuickTime video"));
    EXPECT_THAT(refused(test::video_file({.bytes = domain::kVideoMaxBytes + 1})), testing::HasSubstr("75 MB"));
    EXPECT_EQ(store_.puts, 0);
    EXPECT_EQ(count("local_post_media"), 0);
}

TEST_F(LocalPostMedia, OnlyASignedInPersonsFileIsReadAtAll) {
    // The same answers as the request itself would get.
    EXPECT_EQ(before_body(test::Browser{}), 401u) << "nobody";
    EXPECT_EQ(before_body(test::Browser{.cookie = browser_.cookie, .csrf = ""}), 403u) << "a page of another site, which has the cookie and not the token";
    EXPECT_EQ(before_body(browser_), std::nullopt) << "a signed-in person: the body may be read";
    EXPECT_EQ(router_->body_limit(verb::post, "/api/local-post-media"), domain::kVideoMaxBytes);
    EXPECT_EQ(router_->body_limit(verb::post, "/api/local-posts"), http::Router::kDefaultBodyLimit);
}

TEST_F(LocalPostMedia, TheAppUploadsWithItsToken) {
    // A signed-in app sends a post's photo (D-095). The check before the body knows the caller from the
    // Authorization header alone, as it knows a browser from its cookie.
    const auto token = app_sign_in(staff("phone@heyponi.com"));
    EXPECT_EQ(before_body(bearer(token)), std::nullopt) << "no CSRF token, and the body may be read";
    EXPECT_EQ(before_body(bearer("not-a-token")), 401u) << "nobody's token: the file is never read";

    const auto response = as_app(verb::post, "/api/local-post-media", token, png(1200, 900), {{"content-type", "image/png"}});
    ASSERT_EQ(response.status, 201u) << response.body;
    EXPECT_EQ(json(response).at("created_by").as_string(), "phone@heyponi.com");
    EXPECT_EQ(store_.puts, 1);
}

TEST_F(LocalPostMedia, AFileThatCouldNotBeStoredIsNotRecorded) {
    store_.refuse = true;
    auto failed = upload(png(1200, 900));
    EXPECT_EQ(failed.status, 502u);
    EXPECT_EQ(error_code(failed), "storage_failed");
    store_.refuse = false;
    store_.unreachable = true;
    failed = upload(png(1200, 900));
    EXPECT_EQ(failed.status, 502u);
    EXPECT_EQ(count("local_post_media"), 0);
    EXPECT_EQ(count("audit_log WHERE action = 'local_post_media.upload'"), 0);
}

TEST_F(LocalPosts, WithoutAPublicBucketAPostCanHaveNoPhoto) {
    api_public_store_ = nullptr;
    build({});
    browser_ = sign_in();
    const auto refused = call(verb::post, "/api/local-post-media", browser_, png(1200, 900), {{"content-type", "image/png"}});
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "no_public_bucket");
}

// ---- removing a post at Google --------------------------------------------------------------

TEST_F(LocalPosts, APostThatGoogleHasIsRemovedOnRequestAndADraftIsNot) {
    const auto at_google = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state",
                                             "'google', 'sent', " + test::content_sql(test::standard("Made at Google.")) +
                                                 ", 'accounts/111/locations/9002/localPosts/777', 'live'");
    const auto target = std::format("/api/local-posts/{}/remove", at_google);
    const auto requested = post(target, "");
    ASSERT_EQ(requested.status, 202u) << requested.body;
    EXPECT_EQ(json(requested).at("removal_requested_by").as_string(), "staff@heyponi.com");
    EXPECT_FALSE(json(requested).at("removal_requested_at").is_null());
    EXPECT_EQ(json(requested).at("status").as_string(), "sent") << "until Google has deleted it";
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.remove'"), 1);
    EXPECT_EQ(post(target, "").status, 202u) << "asking again changes nothing";
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.remove'"), 1);
    const auto log = read(std::format("/api/audit-log?object_type=local_post&object_id={}", at_google)).at("items").as_array();
    ASSERT_EQ(log.size(), 1u);
    EXPECT_EQ(log[0].at("action").as_string(), "local_post.remove_requested");
    EXPECT_EQ(log[0].at("after").at("content").at("summary").as_string(), "Made at Google.") << "a copy of what is being deleted";

    const auto a_draft = draft(spa_, "Never sent.");
    const auto refused = post(std::format("/api/local-posts/{}/remove", a_draft), "");
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "local_post_not_at_google");
    EXPECT_EQ(post("/api/local-posts/999999/remove", "").status, 404u);
    EXPECT_EQ(call(verb::post, target).status, 401u);
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.remove'"), 1);
}

// ---- "Refresh" ---------------------------------------------------------------------------

TEST_F(LocalPosts, RefreshQueuesTheReadOfOneLocationNow) {
    const auto target = std::format("/api/locations/{}/local-posts/refresh", spa_);
    const auto queued = post(target, "");
    ASSERT_EQ(queued.status, 202u) << queued.body;
    EXPECT_TRUE(json(queued).at("enqueued").as_bool());
    EXPECT_EQ(count(std::format("jobs WHERE kind = 'local_posts.sync' AND (payload->>'location_id')::bigint = {}", spa_)), 1);
    EXPECT_EQ(post(target, "").status, 202u);
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.sync'"), 2) << "pressed twice, read twice: a read changes nothing at Google";
    const auto log = read("/api/audit-log?action=local_posts.refresh").at("items").as_array();
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[0].at("actor").as_string(), "staff@heyponi.com");
    EXPECT_EQ(log[0].at("object_id").as_string(), std::to_string(spa_));

    EXPECT_EQ(post("/api/locations/999999/local-posts/refresh", "").status, 404u);
    EXPECT_EQ(call(verb::post, target).status, 401u);
    EXPECT_EQ(call(verb::post, target, {.cookie = browser_.cookie, .csrf = ""}).status, 403u) << "a change needs the CSRF token";

    // A location that is switched off is not read.
    switch_location(buffet_, false);
    const auto off = post(std::format("/api/locations/{}/local-posts/refresh", buffet_), "");
    EXPECT_EQ(off.status, 409u);
    EXPECT_EQ(error_code(off), "location_not_synced");
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.sync'"), 2);
}

TEST_F(LocalPosts, AgainstTheGoogleMockNothingAsksGoogleAboutPosts) {
    api_options_.google_mock = true;
    build({});
    browser_ = sign_in();
    const auto refused = post(std::format("/api/locations/{}/local-posts/refresh", spa_), "");
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "local_posts_unavailable");
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.sync'"), 0);
    // No draft is written and none approved either: the mock could not take the post.
    const auto id = draft(spa_, "Written before the mock.");
    EXPECT_EQ(error_code(post(std::format("/api/locations/{}/local-posts", spa_), kStandard)), "local_posts_unavailable");
    EXPECT_EQ(error_code(post(std::format("/api/local-posts/{}/approve", id), kStandard)), "local_posts_unavailable");
    EXPECT_EQ(error_code(post(std::format("/api/local-posts/{}/remove", id), "")), "local_posts_unavailable");
    EXPECT_EQ(error_code(post(std::format("/api/local-posts/{}/copy", id), "")), "local_posts_unavailable") << "as writing a draft is";
    EXPECT_EQ(error_code(post("/api/local-post-media", png(1200, 900))), "local_posts_unavailable");
    EXPECT_EQ(count("local_posts"), 1);
    // What the engine holds can still be read.
    EXPECT_EQ(get("/api/local-posts", browser_).status, 200u);
}

TEST_F(LocalPosts, ALocationSaysWhenItsPostsWereLastRead) {
    const auto before = read(std::format("/api/locations/{}", spa_));
    EXPECT_TRUE(before.at("local_posts_synced_at").is_null());
    EXPECT_TRUE(before.at("local_posts_sync_error").is_null());
    EXPECT_TRUE(before.at("local_posts_sync_error_at").is_null());
    exec(std::format("UPDATE locations SET local_posts_synced_at = '2026-11-10T12:00:00Z', local_posts_sync_error = 'HTTP 503', "
                     "local_posts_sync_error_at = '2026-11-10T13:00:00Z' WHERE id = {}",
                     spa_));
    const auto after = read(std::format("/api/locations/{}", spa_));
    EXPECT_EQ(after.at("local_posts_synced_at").as_string(), "2026-11-10T12:00:00.000000Z");
    EXPECT_EQ(after.at("local_posts_sync_error").as_string(), "HTTP 503");
    EXPECT_EQ(after.at("local_posts_sync_error_at").as_string(), "2026-11-10T13:00:00.000000Z");
}

// ---- what the table itself refuses ------------------------------------------------------

TEST_F(LocalPosts, NothingIsOnItsWayToGoogleWithoutAnApprovalOfItsContent) {
    const std::string columns = "origin, content, status";
    const std::string content = "'system', " + test::content_sql(test::standard("Hello."));
    EXPECT_TRUE(accepted(columns, content + ", 'draft'"));
    EXPECT_FALSE(accepted(columns, content + ", 'approved'")) << "an approved post names who approved it and what";
    EXPECT_FALSE(accepted(columns, content + ", 'sending'"));
    EXPECT_FALSE(accepted(columns + ", decided_by", std::format("{}, 'approved', {}", content, user_)))
        << "the approver alone is not enough: the content approved is kept";
    EXPECT_TRUE(accepted(columns + ", decided_by, approved_content", std::format("{}, 'approved', {}, '{{}}'", content, user_)));
    EXPECT_FALSE(accepted(columns + ", decided_by, approved_content", std::format("{}, 'sending', {}, '{{}}'", content, user_)))
        << "a send that was claimed says when";
    EXPECT_FALSE(accepted(columns, content + ", 'unknown'"));
    EXPECT_FALSE(accepted(columns, content + ", 'posted'")) << "not one of the states";
}

TEST_F(LocalPosts, TheTableKeepsAPostsPartsTogether) {
    // The content is one value (D-088 point 14): a button, an event and a repeat are each whole or absent in it.
    // What the table still holds it to: a kind, the one spelling of a time, and an upload that exists.
    const std::string base = "origin, status, content";
    auto event = test::standard("Hello.");
    event.topic_type = "event";
    event.event = domain::LocalPostEvent{.title = "Open house",
                                         .schedule = {"2026-12-19", "10:00", "2026-12-19", "16:00"},
                                         .recurrence = domain::LocalPostRecurrence{"weekly", "2027-01-31T00:00:00.000000Z"}};
    event.scheduled_time = "2026-12-18T17:00:00.000000Z";
    const std::string draft_values = "'system', 'draft', " + test::content_sql(event);
    EXPECT_TRUE(accepted(base, draft_values));
    EXPECT_FALSE(accepted(base, R"('system', 'draft', '{"summary": "Hello.", "language_code": "en"}')")) << "a post has a kind";
    EXPECT_FALSE(accepted(base, R"('system', 'draft', '{"topic_type": "product", "summary": "Hello.", "language_code": "en"}')"))
        << "one the engine knows";
    EXPECT_FALSE(accepted(base, R"('system', 'draft', '{"topic_type": "standard", "language_code": "en"}')")) << "and a text, set or empty";
    EXPECT_FALSE(accepted(base, R"('system', 'draft', '{"topic_type": "standard", "summary": "Hello.", "language_code": 5}')"));
    EXPECT_FALSE(accepted(base, "'system', 'draft', 'null'"));
    auto respelled = event;
    respelled.scheduled_time = "2026-12-18T17:00:00Z";
    EXPECT_FALSE(accepted(base, "'system', 'draft', " + test::content_sql(respelled))) << "times are compared as text: one spelling";
    respelled = event;
    respelled.event->recurrence->until = "2027-01-31T00:00:60.000000Z";
    EXPECT_FALSE(accepted(base, "'system', 'draft', " + test::content_sql(respelled))) << "and a time that exists";
    EXPECT_FALSE(accepted("origin, status, content", "'google', 'sent', " + test::content_sql(test::standard("Hi."))))
        << "a post made at Google has Google's name";
    EXPECT_FALSE(accepted("origin, status, content, google_resource_name",
                          "'google', 'draft', " + test::content_sql(test::standard("Hi.")) + ", 'accounts/1/locations/2/localPosts/3'"))
        << "and is never a draft";
    EXPECT_FALSE(accepted(base + ", removal_requested_at", draft_values + ", '2026-11-19T10:00:00Z'"))
        << "nothing is removed that Google does not have";
}

TEST_F(LocalPosts, OnePostAtGoogleIsOneRow) {
    const std::string columns = "origin, status, content, google_resource_name";
    const std::string values = "'google', 'sent', " + test::content_sql(test::standard("Hi.")) + ", 'accounts/111/locations/9001/localPosts/5'";
    insert_local_post(spa_, columns, values);
    EXPECT_THROW(insert_local_post(spa_, columns, values), pqxx::unique_violation);
}

// ---- the location's line about its customers ------------------------------------------------

TEST_F(LocalPosts, ALocationSaysWhoItsCustomersAre) {
    // A content setting (D-107): written in the content settings, read by the help with posts.
    const auto target = content_settings_path(spa_);
    EXPECT_EQ(read(target).at("audience").as_string(), "") << "nobody has written one";

    const auto changed = save_content_settings(spa_, R"({"audience": "  Office workers nearby, many of them Mandarin speakers.  "})");
    ASSERT_EQ(changed.status, 200u) << changed.body;
    EXPECT_EQ(json(changed).at("audience").as_string(), "Office workers nearby, many of them Mandarin speakers.");
    EXPECT_EQ(json(save_content_settings(spa_, R"({"base_style": "Plain"})")).at("audience").as_string(),
              "Office workers nearby, many of them Mandarin speakers.")
        << "a field that isn't changed stays";

    const auto log = read("/api/audit-log?action=content_settings.update&object_id=" + std::to_string(spa_)).at("items").as_array();
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[1].at("before").at("audience").as_string(), "");
    EXPECT_EQ(log[1].at("after").at("audience").as_string(), "Office workers nearby, many of them Mandarin speakers.");

    // 500 characters, counted as characters: Chinese is not cut short.
    std::string limit;
    for (int i = 0; i < 500; ++i) limit += "客";
    EXPECT_EQ(save_content_settings(spa_, boost::json::serialize(boost::json::object{{"audience", limit}})).status, 200u);
    EXPECT_EQ(save_content_settings(spa_, boost::json::serialize(boost::json::object{{"audience", limit + "客"}})).status, 400u);
    EXPECT_EQ(save_content_settings(spa_, R"({"audience": 5})").status, 400u);
    // The location's own change does not take it.
    EXPECT_EQ(patch_current("/api/locations/" + std::to_string(spa_), R"({"audience": "Families"})").status, 400u);
}

// ---- copying a post as a new draft (D-094) ----------------------------------------------------

TEST_F(LocalPosts, ACopyOfAPostWrittenHereIsANewDraftOfTheCallerWithItsUpload) {
    const auto media = insert_upload({});
    auto content = test::standard("Fall specials start Monday.");
    content.call_to_action = domain::LocalPostCallToAction{.action_type = "book", .url = "https://example.com/book"};
    content.media_ids = {media};
    content.scheduled_time = "2026-12-19T17:00:00.000000Z";
    // Sent long ago by someone else: the copy is the caller's.
    const auto source = insert_local_post(spa_, "origin, status, content, google_resource_name, google_state, sent_at, google_media",
                                          "'system', 'sent', " + test::content_sql(content) +
                                              R"(, 'accounts/111/locations/9001/localPosts/41', 'scheduled', '2026-11-01T00:00:00Z',
                                                 '[{"format": "photo", "url": "https://lh3.googleusercontent.com/p/a"}]')");
    const auto copied = post(std::format("/api/local-posts/{}/copy", source), "");
    ASSERT_EQ(copied.status, 201u) << copied.body;
    const auto copy = json(copied);
    EXPECT_NE(copy.at("id").as_int64(), source);
    EXPECT_EQ(copy.at("status").as_string(), "draft");
    EXPECT_EQ(copy.at("origin").as_string(), "system");
    EXPECT_EQ(copy.at("location_id").as_int64(), spa_);
    EXPECT_EQ(copy.at("created_by").as_string(), "staff@heyponi.com");
    EXPECT_TRUE(copy.at("status_reason").is_null()) << "nothing was left out";
    EXPECT_TRUE(copy.at("google_resource_name").is_null());
    EXPECT_EQ(copy.at("summary").as_string(), "Fall specials start Monday.");
    EXPECT_EQ(copy.at("call_to_action").at("url").as_string(), "https://example.com/book");
    EXPECT_EQ(copy.at("scheduled_time").as_string(), "2026-12-19T17:00:00.000000Z");
    EXPECT_EQ(copy.at("media_ids"), boost::json::value(boost::json::array{media})) << "one upload serves several posts";
    ASSERT_EQ(copy.at("media").as_array().size(), 1u);
    EXPECT_EQ(copy.at("media").as_array()[0].at("url").as_string(), "https://storage.googleapis.com/poni-public-test/p/abc123.jpg");
    EXPECT_TRUE(std::ranges::all_of(copy.at("checks").as_array(), [](const auto& check) { return check.at("passed").as_bool(); }));

    EXPECT_EQ(status_of(source), "sent") << "the post copied is untouched";
    EXPECT_EQ(count("jobs"), 0) << "nothing is queued: the copy waits for an approval like any draft";
    const auto log = read(std::format("/api/audit-log?object_type=local_post&object_id={}", copy.at("id").as_int64())).at("items").as_array();
    ASSERT_EQ(log.size(), 1u);
    EXPECT_EQ(log[0].at("action").as_string(), "local_post.copy");
    EXPECT_EQ(log[0].at("actor").as_string(), "staff@heyponi.com");
    EXPECT_EQ(log[0].at("after").at("copied_from").as_int64(), source);
    EXPECT_EQ(log[0].at("after").at("content").at("summary").as_string(), "Fall specials start Monday.");
}

TEST_F(LocalPosts, WhatADraftCannotHoldIsLeftOutOfACopyAndNamed) {
    // An alert, with a button only Google writes and a time that has passed.
    auto content = test::standard("Closed for the storm today.");
    content.topic_type = "alert";
    content.call_to_action = domain::LocalPostCallToAction{.action_type = "get_offer", .url = "https://example.com"};
    content.scheduled_time = "2026-01-05T09:00:00.000000Z";
    const auto source = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state",
                                          "'google', 'sent', " + test::content_sql(content) + ", 'accounts/111/locations/9002/localPosts/63', 'live'");
    const auto copied = post(std::format("/api/local-posts/{}/copy", source), "");
    ASSERT_EQ(copied.status, 201u) << copied.body;
    const auto copy = json(copied);
    EXPECT_EQ(copy.at("topic_type").as_string(), "standard");
    EXPECT_TRUE(copy.at("call_to_action").is_null());
    EXPECT_TRUE(copy.at("scheduled_time").is_null());
    EXPECT_EQ(copy.at("summary").as_string(), "Closed for the storm today.");
    const std::string reason(copy.at("status_reason").as_string());
    EXPECT_THAT(reason, testing::HasSubstr(std::format("Copied from post {}", source)));
    EXPECT_THAT(reason, testing::HasSubstr("\"alert\""));
    EXPECT_THAT(reason, testing::HasSubstr("the button \"get_offer\""));
    EXPECT_THAT(reason, testing::HasSubstr("the time to publish at, which has passed"));
    // The copy is a draft like any other: it can be edited, and its reason goes with the edit.
    const auto copy_path = std::format("/api/local-posts/{}", copy.at("id").as_int64());
    const auto saved = put(copy_path + "/content", kStandard, if_match(etag(copy_path, browser_)));
    ASSERT_EQ(saved.status, 200u) << saved.body;
    EXPECT_TRUE(json(saved).at("status_reason").is_null());
}

TEST_F(LocalPosts, AnOfferWhoseDatesGoogleLacksIsCopiedAsAnUpdateAndOneNoDraftCanHoldIsRefused) {
    // An offer as Google may list it: no event (its schedule lacked a date), a code, a button.
    auto offer = test::standard("Two for one.");
    offer.topic_type = "offer";
    offer.offer = domain::LocalPostOffer{.coupon_code = "TWO", .redeem_online_url = std::nullopt, .terms_conditions = std::nullopt};
    offer.call_to_action = domain::LocalPostCallToAction{.action_type = "shop", .url = "https://example.com"};
    const auto source = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state",
                                          "'google', 'sent', " + test::content_sql(offer) + ", 'accounts/111/locations/9002/localPosts/65', 'live'");
    const auto copied = post(std::format("/api/local-posts/{}/copy", source), "");
    ASSERT_EQ(copied.status, 201u) << copied.body;
    const auto copy = json(copied);
    EXPECT_EQ(copy.at("topic_type").as_string(), "standard");
    EXPECT_TRUE(copy.at("offer").is_null());
    EXPECT_EQ(copy.at("call_to_action").at("action_type").as_string(), "shop") << "an update may have the button";
    EXPECT_THAT(std::string(copy.at("status_reason").as_string()), testing::HasSubstr("whose dates Google's post lacks"));

    // A code longer than a draft takes: no draft can hold it, so nothing is written.
    offer.event = domain::LocalPostEvent{.title = "Two for one",
                                         .schedule = {.start_date = "2026-12-01", .start_time = "00:00", .end_date = "2026-12-31", .end_time = "23:59"},
                                         .recurrence = std::nullopt};
    offer.call_to_action.reset();
    offer.offer->coupon_code = std::string(59, 'A');
    const auto long_code = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state",
                                             "'google', 'sent', " + test::content_sql(offer) + ", 'accounts/111/locations/9002/localPosts/66', 'live'");
    const auto drafts = count("local_posts WHERE status = 'draft'");
    const auto refused = post(std::format("/api/local-posts/{}/copy", long_code), "");
    EXPECT_EQ(refused.status, 409u) << refused.body;
    EXPECT_EQ(error_code(refused), "local_post_not_copyable");
    EXPECT_EQ(count("local_posts WHERE status = 'draft'"), drafts);
}

TEST_F(LocalPosts, AnyPostCanBeCopiedWhateverItsStatus) {
    for (const std::string status : {"draft", "approved", "sending", "sent", "unknown", "failed", "rejected", "removed"}) {
        const auto source = in_status(status, "Post that was " + status + ".");
        const auto copied = post(std::format("/api/local-posts/{}/copy", source), "");
        ASSERT_EQ(copied.status, 201u) << status << ": " << copied.body;
        EXPECT_EQ(json(copied).at("status").as_string(), "draft") << status;
        EXPECT_EQ(json(copied).at("summary").as_string(), "Post that was " + status + ".");
        EXPECT_EQ(status_of(source), status) << "the post copied stays as it was";
    }
    EXPECT_EQ(count("jobs"), 0);
}

TEST_F(LocalPosts, ACopyIsRefusedWhereWritingADraftIsRefused) {
    const auto source = draft(spa_, "Still here.");
    const auto target = std::format("/api/local-posts/{}/copy", source);
    EXPECT_EQ(post("/api/local-posts/999999/copy", "").status, 404u);
    EXPECT_EQ(call(verb::post, target).status, 401u);
    EXPECT_EQ(call(verb::post, target, {.cookie = browser_.cookie, .csrf = ""}).status, 403u) << "a change needs the CSRF token";
    switch_location(spa_, false);
    const auto off = post(target, "");
    EXPECT_EQ(off.status, 409u);
    EXPECT_EQ(error_code(off), "location_not_synced") << "as writing a draft for that location";
    EXPECT_EQ(count("local_posts"), 1);
}

// ---- a copy of a post made at Google brings its photos (D-114) --------------------------------

namespace {

// A made-up address of a photo on Google's media host.
std::string at_google(std::string_view id) { return std::format("https://lh3.googleusercontent.com/p/{}", id); }

class GoogleCopies : public LocalPosts {
protected:
    using Outcome = test::FakeMediaDownloader::Outcome;

    // A post of the buffet made in Google's own interface, showing these files ({format, address}) in order.
    std::int64_t made_at_google(const std::vector<std::pair<std::string, std::string>>& files) {
        boost::json::array media;
        for (const auto& [format, url] : files) media.push_back(boost::json::object{{"format", format}, {"url", url}});
        return insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state, google_media",
                                 std::format("'google', 'sent', {}, 'accounts/111/locations/9002/localPosts/{}', 'live', '{}'",
                                             test::content_sql(test::standard("Made at Google.")), ++google_posts_, boost::json::serialize(media)));
    }
    http::Response copy_post(std::int64_t id) { return post(std::format("/api/local-posts/{}/copy", id), ""); }
    // The reason of a copy that left these out.
    static std::string left_out(std::int64_t source, std::string_view what) { return std::format("Copied from post {}. Left out: {}.", source, what); }
    // The bytes an upload's object holds in the bucket.
    std::string stored_bytes(std::int64_t media) {
        const auto name = value<std::string>(std::format("SELECT object_name FROM local_post_media WHERE id = {}", media));
        return std::string(store_.objects.at(name).bytes());
    }
    // Nothing of a copy was recorded: no draft beyond `posts`, no upload, no audit entry of either.
    void expect_nothing_recorded(long posts) {
        EXPECT_EQ(count("local_posts"), posts);
        EXPECT_EQ(count("local_post_media"), 0);
        EXPECT_EQ(count("audit_log WHERE action IN ('local_post.copy', 'local_post_media.upload')"), 0);
    }
    int google_posts_ = 800;
};

}  // namespace

TEST_F(GoogleCopies, ACopyOfAPostMadeAtGoogleBringsItsPhotosInOrder) {
    const std::vector<std::string> photos{png(1200, 900, 20 * 1024), png(900, 900, 300 * 1024), png(250, 4000, 5 * 1024 * 1024)};
    const std::vector<std::string> addresses{at_google("first"), at_google("second"), at_google("third")};
    for (std::size_t i = 0; i < photos.size(); ++i) media_.serve(addresses[i], photos[i]);
    const auto source = made_at_google({{"photo", addresses[0]}, {"photo", addresses[1]}, {"photo", addresses[2]}});

    const auto copied = copy_post(source);
    ASSERT_EQ(copied.status, 201u) << copied.body;
    const auto copy = json(copied);
    EXPECT_EQ(media_.asked, addresses) << "one after another, in Google's order";
    EXPECT_EQ(copy.at("status").as_string(), "draft");
    EXPECT_EQ(copy.at("origin").as_string(), "system");
    EXPECT_EQ(copy.at("copied_from_id").as_int64(), source);
    EXPECT_TRUE(copy.at("status_reason").is_null()) << "nothing was left out";
    const auto& ids = copy.at("media_ids").as_array();
    ASSERT_EQ(ids.size(), 3u);
    const auto& shown = copy.at("media").as_array();
    ASSERT_EQ(shown.size(), 3u);
    for (std::size_t i = 0; i < ids.size(); ++i) {
        const auto media = ids[i].as_int64();
        EXPECT_EQ(stored_bytes(media), photos[i]) << "file " << i + 1 << " is stored exactly as Google served it";
        EXPECT_EQ(value<std::int64_t>(std::format("SELECT created_by FROM local_post_media WHERE id = {}", media)), user_)
            << "an upload of the person copying";
        EXPECT_EQ(value<std::string>(std::format("SELECT format FROM local_post_media WHERE id = {}", media)), "photo");
        EXPECT_THAT(std::string(shown[i].at("url").as_string()), testing::StartsWith("https://storage.googleapis.com/poni-public-test/p/"));
    }
    EXPECT_EQ(store_.puts, 3);
    EXPECT_TRUE(std::ranges::all_of(copy.at("checks").as_array(), [](const auto& check) { return check.at("passed").as_bool(); }));

    EXPECT_EQ(count("audit_log WHERE action = 'local_post_media.upload'"), 3);
    EXPECT_EQ(count("audit_log WHERE action = 'local_post.copy'"), 1);
    EXPECT_EQ(value<std::string>(std::format("SELECT origin FROM local_posts WHERE id = {}", source)), "google") << "the source is untouched";
    EXPECT_EQ(status_of(source), "sent");
    EXPECT_EQ(count("jobs"), 0) << "nothing is queued: the copy waits for an approval like any draft";
}

TEST_F(GoogleCopies, AVideoIsLeftOutAndNamed) {
    media_.serve(at_google("one"), png(1200, 900));
    media_.serve(at_google("three"), png(1200, 900));
    const auto source = made_at_google({{"photo", at_google("one")}, {"video", at_google("two")}, {"photo", at_google("three")}});
    const auto copied = copy_post(source);
    ASSERT_EQ(copied.status, 201u) << copied.body;
    EXPECT_EQ(media_.asked, (std::vector<std::string>{at_google("one"), at_google("three")})) << "a video's still is not downloaded";
    EXPECT_EQ(json(copied).at("media_ids").as_array().size(), 2u);
    EXPECT_EQ(json(copied).at("status_reason").as_string(),
              left_out(source, "file 2 (Google's still of a video): videos are not copied, so upload the video again"));
}

TEST_F(GoogleCopies, APhotoGoogleNoLongerServesIsLeftOut) {
    media_.serve(at_google("here"), png(1200, 900));
    media_.answer(at_google("gone"), Outcome::gone);
    const auto source = made_at_google({{"photo", at_google("here")}, {"photo", at_google("gone")}});
    const auto copied = copy_post(source);
    ASSERT_EQ(copied.status, 201u) << copied.body;
    EXPECT_EQ(json(copied).at("media_ids").as_array().size(), 1u);
    EXPECT_EQ(json(copied).at("status_reason").as_string(),
              left_out(source, "file 2 (a photo): Google no longer serves it, so upload the photo again"));
}

TEST_F(GoogleCopies, AnAddressOfAnotherShapeIsLeftOut) {
    media_.answer("https://media.example.invalid/photo.jpg", Outcome::not_allowed);
    const auto source = made_at_google({{"photo", "https://media.example.invalid/photo.jpg"}});
    const auto copied = copy_post(source);
    ASSERT_EQ(copied.status, 201u) << copied.body;
    EXPECT_TRUE(json(copied).at("media_ids").as_array().empty());
    EXPECT_EQ(json(copied).at("status_reason").as_string(),
              left_out(source, "file 1 (a photo): Google's address of it is not one the engine downloads from, so upload the photo again"));
    EXPECT_EQ(count("local_post_media"), 0);
}

TEST_F(GoogleCopies, APhotoThatFailsTheChecksIsLeftOut) {
    std::string gif = "GIF89a";
    gif.resize(20 * 1024, 'x');
    media_.serve(at_google("small"), png(1200, 900, 5 * 1024));
    media_.serve(at_google("narrow"), png(1200, 249));
    media_.serve(at_google("gif"), gif);
    media_.answer(at_google("large"), Outcome::too_large);
    const auto source =
        made_at_google({{"photo", at_google("small")}, {"photo", at_google("narrow")}, {"photo", at_google("gif")}, {"photo", at_google("large")}});
    const auto copied = copy_post(source);
    ASSERT_EQ(copied.status, 201u) << copied.body;
    EXPECT_TRUE(json(copied).at("media_ids").as_array().empty());
    EXPECT_EQ(json(copied).at("status_reason").as_string(),
              left_out(source,
                       "file 1 (a photo): it is smaller than 10 KB, so upload a larger copy; "
                       "file 2 (a photo): it is 1200 by 249 pixels, under 250 on the short side, so upload a larger copy; "
                       "file 3 (a photo): Google served neither a JPG nor a PNG, so upload the photo again; "
                       "file 4 (a photo): it is larger than 5 MB at full size, which Google does not take, so upload a smaller copy"));
    EXPECT_EQ(store_.puts, 0) << "nothing that fails the checks goes into the bucket";
    EXPECT_EQ(count("local_post_media"), 0);
}

TEST_F(GoogleCopies, TheCopyStopsWhenItsDownloadsRunTooLong) {
    media_.serve(at_google("slow"), png(1200, 900));
    media_.serve(at_google("next"), png(1200, 900));
    media_.during = [&](const std::string& url) {
        if (url == at_google("slow")) clock_.advance(61s);
    };
    const auto source = made_at_google({{"photo", at_google("slow")}, {"photo", at_google("next")}});
    const auto posts = count("local_posts");
    const auto stopped = copy_post(source);
    EXPECT_EQ(stopped.status, 502u) << stopped.body;
    EXPECT_EQ(error_code(stopped), "local_post_media_unavailable");
    EXPECT_EQ(media_.asked, (std::vector<std::string>{at_google("slow")})) << "no download starts after a minute";
    expect_nothing_recorded(posts);
}

TEST_F(GoogleCopies, WithoutAPublicBucketEveryPhotoIsLeftOut) {
    api_public_store_ = nullptr;
    build({});
    browser_ = sign_in();
    const auto source = made_at_google({{"photo", at_google("a")}, {"photo", at_google("b")}});
    const auto copied = copy_post(source);
    ASSERT_EQ(copied.status, 201u) << copied.body;
    EXPECT_TRUE(media_.asked.empty()) << "nothing is downloaded that could not be kept";
    EXPECT_TRUE(json(copied).at("media_ids").as_array().empty());
    EXPECT_EQ(json(copied).at("status_reason").as_string(),
              left_out(source,
                       "file 1 (a photo): the engine has no public bucket to keep a copy in, so upload the photo again; "
                       "file 2 (a photo): the engine has no public bucket to keep a copy in, so upload the photo again"));
}

TEST_F(GoogleCopies, ADownloadThatMayPassMakesNoCopy) {
    media_.serve(at_google("fine"), png(1200, 900));
    media_.answer(at_google("busy"), Outcome::failed);
    const auto source = made_at_google({{"photo", at_google("fine")}, {"photo", at_google("busy")}});
    const auto posts = count("local_posts");
    const auto failed = copy_post(source);
    EXPECT_EQ(failed.status, 502u) << failed.body;
    EXPECT_EQ(error_code(failed), "local_post_media_unavailable");
    expect_nothing_recorded(posts);
    EXPECT_EQ(store_.puts, 1) << "the photo already put stays in the bucket without a row, as after a failed upload";
}

TEST_F(GoogleCopies, AStoreThatFailsMakesNoCopy) {
    media_.serve(at_google("a"), png(1200, 900));
    const auto source = made_at_google({{"photo", at_google("a")}});
    const auto posts = count("local_posts");
    store_.refuse = true;
    auto failed = copy_post(source);
    EXPECT_EQ(failed.status, 502u) << failed.body;
    EXPECT_EQ(error_code(failed), "local_post_media_unavailable");
    store_.refuse = false;
    store_.unreachable = true;
    failed = copy_post(source);
    EXPECT_EQ(failed.status, 502u) << failed.body;
    EXPECT_EQ(error_code(failed), "local_post_media_unavailable");
    expect_nothing_recorded(posts);
}

TEST_F(GoogleCopies, ASourceWithUploadsSharesThemAndDownloadsNothing) {
    const auto upload = insert_upload({});
    auto content = test::standard("Sent from here.");
    content.media_ids = {upload};
    // Google shows its own copy of the upload, and maybe other photos set in its interface since.
    const auto source = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state, sent_at, google_media",
                                          std::format("'system', 'sent', {}, 'accounts/111/locations/9002/localPosts/90', 'live', "
                                                      "'2026-11-01T00:00:00Z', '[{{\"format\": \"photo\", \"url\": \"{}\"}}]'",
                                                      test::content_sql(content), at_google("changed")));
    const auto copied = copy_post(source);
    ASSERT_EQ(copied.status, 201u) << copied.body;
    EXPECT_EQ(json(copied).at("media_ids"), boost::json::value(boost::json::array{upload}));
    EXPECT_TRUE(media_.asked.empty());
    EXPECT_EQ(count("local_post_media"), 1);
    EXPECT_TRUE(json(copied).at("status_reason").is_null());
}

TEST_F(GoogleCopies, ASourceDeletedMeanwhileIsNotFound) {
    media_.serve(at_google("a"), png(1200, 900));
    const auto source = made_at_google({{"photo", at_google("a")}});
    media_.during = [&](const std::string&) { exec(std::format("DELETE FROM local_posts WHERE id = {}", source)); };
    const auto posts = count("local_posts");
    const auto gone = copy_post(source);
    EXPECT_EQ(gone.status, 404u) << gone.body;
    expect_nothing_recorded(posts - 1);
}

TEST_F(GoogleCopies, ALocationSwitchedOffMeanwhileIsRefused) {
    media_.serve(at_google("a"), png(1200, 900));
    const auto source = made_at_google({{"photo", at_google("a")}});
    media_.during = [&](const std::string&) { exec(std::format("UPDATE locations SET enabled = false WHERE id = {}", buffet_)); };
    const auto posts = count("local_posts");
    const auto off = copy_post(source);
    EXPECT_EQ(off.status, 409u) << off.body;
    EXPECT_EQ(error_code(off), "location_not_synced");
    expect_nothing_recorded(posts);
}

TEST_F(GoogleCopies, ACopyNoDraftCanHoldDownloadsNothing) {
    // An offer with a code longer than a draft takes, and two photos Google would serve.
    auto offer = test::standard("Two for one.");
    offer.topic_type = "offer";
    offer.event = domain::LocalPostEvent{.title = "Two for one",
                                         .schedule = {.start_date = "2026-12-01", .start_time = "00:00", .end_date = "2026-12-31", .end_time = "23:59"},
                                         .recurrence = std::nullopt};
    offer.offer = domain::LocalPostOffer{.coupon_code = std::string(59, 'A'), .redeem_online_url = std::nullopt, .terms_conditions = std::nullopt};
    media_.serve(at_google("one"), png(1200, 900));
    media_.serve(at_google("two"), png(1200, 900));
    const auto source = insert_local_post(
        buffet_, "origin, status, content, google_resource_name, google_state, google_media",
        std::format("'google', 'sent', {}, 'accounts/111/locations/9002/localPosts/{}', 'live', "
                    "'[{{\"format\": \"photo\", \"url\": \"{}\"}}, {{\"format\": \"photo\", \"url\": \"{}\"}}]'",
                    test::content_sql(offer), ++google_posts_, at_google("one"), at_google("two")));
    const auto posts = count("local_posts");
    const auto refused = copy_post(source);
    EXPECT_EQ(refused.status, 409u) << refused.body;
    EXPECT_EQ(error_code(refused), "local_post_not_copyable");
    EXPECT_THAT(refused.body, testing::HasSubstr("The post cannot be copied as a draft:"));
    EXPECT_TRUE(media_.asked.empty()) << "nothing is downloaded for a copy that is refused";
    EXPECT_TRUE(store_.objects.empty()) << "and nothing is put into the bucket";
    expect_nothing_recorded(posts);
}

// ---- deleting a draft (D-094) --------------------------------------------------------------------

TEST_F(LocalPosts, ADraftOrARejectedPostIsDeletedAndTheAuditLogKeepsWhatItSaid) {
    const auto media = insert_upload({});
    auto content = test::standard("Never sent.");
    content.media_ids = {media};
    const auto a_draft = insert_local_post(spa_, "origin, status, content, created_by",
                                           std::format("'system', 'draft', {}, {}", test::content_sql(content), user_));
    const auto deleted = del_current(std::format("/api/local-posts/{}", a_draft));
    ASSERT_EQ(deleted.status, 204u) << deleted.body;
    EXPECT_EQ(count(std::format("local_posts WHERE id = {}", a_draft)), 0);
    EXPECT_EQ(get(std::format("/api/local-posts/{}", a_draft), browser_).status, 404u);
    EXPECT_EQ(count(std::format("local_post_media WHERE id = {}", media)), 1) << "the upload stays for other posts";
    const auto log = read(std::format("/api/audit-log?object_type=local_post&object_id={}", a_draft)).at("items").as_array();
    ASSERT_EQ(log.size(), 1u);
    EXPECT_EQ(log[0].at("action").as_string(), "local_post.delete");
    EXPECT_EQ(log[0].at("actor").as_string(), "staff@heyponi.com");
    const auto& before = log[0].at("before");
    EXPECT_EQ(before.at("status").as_string(), "draft");
    EXPECT_EQ(before.at("location_id").as_int64(), spa_);
    EXPECT_EQ(before.at("created_by_user_id").as_int64(), user_);
    EXPECT_EQ(before.at("content").at("summary").as_string(), "Never sent.");
    EXPECT_EQ(before.at("content").at("media_ids"), boost::json::value(boost::json::array{media}));
    EXPECT_TRUE(before.at("copied_from_id").is_null()) << "a draft written new was copied from nothing";
    EXPECT_EQ(del(std::format("/api/local-posts/{}", a_draft)).status, 404u) << "deleting again finds nothing";

    const auto rejected = in_status("rejected", "Decided against.");
    exec(std::format("UPDATE local_posts SET status_reason = 'Wrong week.' WHERE id = {}", rejected));
    ASSERT_EQ(del_current(std::format("/api/local-posts/{}", rejected)).status, 204u);
    const auto rejected_log = read(std::format("/api/audit-log?object_type=local_post&object_id={}", rejected)).at("items").as_array();
    ASSERT_EQ(rejected_log.size(), 1u);
    EXPECT_EQ(rejected_log[0].at("before").at("status").as_string(), "rejected");
    EXPECT_EQ(rejected_log[0].at("before").at("status_reason").as_string(), "Wrong week.");
    EXPECT_EQ(count("jobs"), 0) << "nothing goes to Google";
}

TEST_F(LocalPosts, NothingGoogleHasOrMayHaveIsDeleted) {
    for (const std::string status : {"approved", "sending", "sent", "unknown", "failed", "removed"}) {
        const auto id = in_status(status);
        const auto refused = del_current(std::format("/api/local-posts/{}", id));
        EXPECT_EQ(refused.status, 409u) << status;
        EXPECT_EQ(error_code(refused), "local_post_not_open") << status;
        EXPECT_EQ(status_of(id), status) << "the row stays";
    }
    // A post made in Google's own interface.
    const auto at_google = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state",
                                             "'google', 'sent', " + test::content_sql(test::standard("Made at Google.")) +
                                                 ", 'accounts/111/locations/9002/localPosts/64', 'live'");
    EXPECT_EQ(error_code(del_current(std::format("/api/local-posts/{}", at_google))), "local_post_not_open");
    EXPECT_EQ(count("audit_log WHERE action = 'local_post.delete'"), 0);

    const auto a_draft = draft(spa_, "Kept.");
    const auto target = std::format("/api/local-posts/{}", a_draft);
    EXPECT_EQ(call(verb::delete_, target).status, 401u);
    EXPECT_EQ(call(verb::delete_, target, {.cookie = browser_.cookie, .csrf = ""}).status, 403u);
    EXPECT_EQ(count(std::format("local_posts WHERE id = {}", a_draft)), 1);
}

// ---- the list by several states (D-094) -------------------------------------------------------------

TEST_F(LocalPosts, TheListFiltersBySeveralStatusesAndGoogleStates) {
    const auto a_draft = in_status("draft");
    const auto rejected = in_status("rejected");
    const auto live = in_status("sent");
    const auto scheduled = in_status("sent");
    exec(std::format("UPDATE local_posts SET google_state = 'scheduled' WHERE id = {}", scheduled));
    const auto recurring = in_status("sent");
    exec(std::format("UPDATE local_posts SET google_state = 'recurring' WHERE id = {}", recurring));
    const auto removed = in_status("removed");
    const auto sorted = [](std::vector<std::int64_t> v) {
        std::ranges::sort(v);
        return v;
    };

    EXPECT_EQ(sorted(ids("?status=draft,rejected")), sorted({a_draft, rejected}));
    EXPECT_EQ(sorted(ids("?status=draft&status=rejected")), sorted({a_draft, rejected})) << "the parameter repeated says the same";
    EXPECT_EQ(sorted(ids("?google_state=live,recurring")), sorted({live, recurring, removed})) << "a removed post keeps the state last read";
    EXPECT_EQ(sorted(ids("?status=sent&google_state=live,recurring")), sorted({live, recurring}));
    EXPECT_EQ(ids("?status=sent&google_state=scheduled"), (std::vector<std::int64_t>{scheduled}));
    EXPECT_EQ(sorted(ids("?status=rejected,removed,failed")), sorted({rejected, removed}));
    EXPECT_EQ(ids("?status=draft"), (std::vector<std::int64_t>{a_draft}));
    EXPECT_EQ(ids("?status=").size(), 6u) << "an empty value is no filter";
    EXPECT_EQ(read("/api/local-posts?status=sent&google_state=live,recurring").at("total").as_int64(), 2);

    EXPECT_EQ(sorted(ids("?google_state=live,")), sorted({live, removed})) << "a trailing comma adds an empty value, which is none";
    for (const auto* bad : {"?status=draft,posted", "?google_state=gone", "?status=Draft"}) {
        EXPECT_EQ(get(std::string("/api/local-posts") + bad, browser_).status, 400u) << bad;
    }
}

// ---- the phone app's second round (D-094) ---------------------------------------------------------

TEST_F(LocalPosts, TheListIsOldestFirstWithOrderAscAndPagesTheSameWayBack) {
    const auto old_google = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state, google_created_at",
                                              "'google', 'sent', " + test::content_sql(test::standard("Summer night.")) +
                                                  ", 'accounts/111/locations/9002/localPosts/1', 'live', '2026-08-28T22:40:31Z'");
    // Two drafts written at the same moment: the id decides between them, in both directions.
    const auto first = draft(spa_, "First.");
    const auto same_time = draft(buffet_, "Same time.");
    clock_.advance(1min);
    const auto last = draft(spa_, "Last.");

    const std::vector<std::int64_t> newest_first{last, same_time, first, old_google};
    EXPECT_EQ(ids(""), newest_first) << "without `order`, as before";
    EXPECT_EQ(ids("?order=desc"), newest_first);
    const std::vector<std::int64_t> oldest_first(newest_first.rbegin(), newest_first.rend());
    EXPECT_EQ(ids("?order=asc"), oldest_first);

    // Page by page, each direction is the other one read backwards.
    std::vector<std::int64_t> paged;
    for (const auto* page : {"1", "2"}) {
        const auto items = ids(std::format("?order=asc&per_page=2&page={}", page));
        EXPECT_EQ(items.size(), 2u) << page;
        paged.insert(paged.end(), items.begin(), items.end());
    }
    EXPECT_EQ(paged, oldest_first);
    EXPECT_EQ(read("/api/local-posts?order=asc&per_page=2&page=2").at("total").as_int64(), 4);
    EXPECT_EQ(ids("?order=asc&status=draft&location_id=" + std::to_string(spa_)), (std::vector<std::int64_t>{first, last}));

    EXPECT_EQ(ids("?sort=post_time"), newest_first) << "the one key, named";
    EXPECT_EQ(ids("?sort=post_time&order=asc"), oldest_first);

    for (const auto* bad : {"?order=up", "?order=ASC", "?order=asc,desc", "?sort=created_at", "?sort=id", "?sort=post_time,id"}) {
        EXPECT_EQ(get(std::string("/api/local-posts") + bad, browser_).status, 400u) << bad;
    }
    EXPECT_EQ(ids("?order="), newest_first) << "an empty value is no value, as for reviews";
}

TEST_F(LocalPosts, GoogleStateNoneTakesThePostsThatHaveNoState) {
    const auto a_draft = in_status("draft");
    const auto rejected = in_status("rejected");
    // Sent, and not yet read back from Google.
    const auto not_read_back = in_status("sent");
    exec(std::format("UPDATE local_posts SET google_state = NULL WHERE id = {}", not_read_back));
    const auto live = in_status("sent");
    const auto processing = in_status("sent");
    exec(std::format("UPDATE local_posts SET google_state = 'processing' WHERE id = {}", processing));
    const auto sorted = [](std::vector<std::int64_t> v) {
        std::ranges::sort(v);
        return v;
    };

    EXPECT_EQ(sorted(ids("?google_state=none")), sorted({a_draft, rejected, not_read_back}));
    EXPECT_EQ(sorted(ids("?google_state=none,live")), sorted({a_draft, rejected, not_read_back, live})) << "both kinds";
    EXPECT_EQ(sorted(ids("?google_state=live&google_state=none")), sorted({a_draft, rejected, not_read_back, live}));
    EXPECT_EQ(ids("?google_state=none&status=sent"), (std::vector<std::int64_t>{not_read_back}));
    EXPECT_EQ(sorted(ids("?google_state=none,live&status=sent")), sorted({not_read_back, live}));
    EXPECT_EQ(sorted(ids("?google_state=none,processing&status=draft,sent")), sorted({a_draft, not_read_back, processing}));
    EXPECT_EQ(read("/api/local-posts?google_state=none").at("total").as_int64(), 3);
    EXPECT_EQ(sorted(ids("?google_state=live,processing")), sorted({live, processing})) << "without `none`, as before";

    // `none` is a word of the filter: the posts it finds have no state.
    for (const auto& item : read("/api/local-posts?google_state=none").at("items").as_array()) {
        EXPECT_TRUE(item.at("google_state").is_null()) << item.at("id").as_int64();
    }
    for (const auto* bad : {"?google_state=None", "?google_state=null", "?status=none"}) {
        EXPECT_EQ(get(std::string("/api/local-posts") + bad, browser_).status, 400u) << bad;
    }
}

TEST_F(LocalPosts, ACopyNamesItsSourceAndTheSourceListsItsCopiesNewestFirst) {
    const auto source = draft(spa_, "Fall specials start Monday.");
    const auto copy_of = [&](std::int64_t id) {
        const auto copied = post(std::format("/api/local-posts/{}/copy", id), "");
        EXPECT_EQ(copied.status, 201u) << copied.body;
        return json(copied);
    };
    const auto first = copy_of(source);
    EXPECT_EQ(first.at("copied_from_id").as_int64(), source) << "the copy's answer says what it was copied from";
    EXPECT_TRUE(first.at("copies").as_array().empty());
    const auto first_id = first.at("id").as_int64();
    clock_.advance(1min);
    const auto second_id = copy_of(source).at("id").as_int64();

    const auto copies = [&](std::int64_t id) {
        std::vector<std::pair<std::int64_t, std::string>> out;
        for (const auto& c : read(std::format("/api/local-posts/{}", id)).at("copies").as_array()) {
            out.emplace_back(c.at("id").as_int64(), std::string(c.at("status").as_string()));
            EXPECT_EQ(c.as_object().size(), 2u) << "an id and a status";
        }
        return out;
    };
    using Copies = std::vector<std::pair<std::int64_t, std::string>>;
    EXPECT_EQ(copies(source), (Copies{{second_id, "draft"}, {first_id, "draft"}}));
    EXPECT_TRUE(read(std::format("/api/local-posts/{}", source)).at("copied_from_id").is_null()) << "the source was written new";
    EXPECT_EQ(read(std::format("/api/local-posts/{}", second_id)).at("copied_from_id").as_int64(), source);
    // The list shows the same.
    for (const auto& item : read("/api/local-posts").at("items").as_array()) {
        if (item.at("id").as_int64() == source) EXPECT_EQ(item.at("copies").as_array().size(), 2u);
    }

    // The status in `copies` is the copy's as it is now; the source is untouched by what happens to a copy.
    ASSERT_EQ(post(std::format("/api/local-posts/{}/reject", first_id), "").status, 200u);
    EXPECT_EQ(copies(source), (Copies{{second_id, "draft"}, {first_id, "rejected"}}));
    EXPECT_EQ(status_of(source), "draft");
    EXPECT_EQ(read(std::format("/api/local-posts/{}", first_id)).at("copied_from_id").as_int64(), source)
        << "a copy keeps its link whatever becomes of it";

    // A copy that is deleted leaves its source's list.
    ASSERT_EQ(del_current(std::format("/api/local-posts/{}", second_id)).status, 204u);
    EXPECT_EQ(copies(source), (Copies{{first_id, "rejected"}}));
    const auto deleted = read(std::format("/api/audit-log?object_type=local_post&object_id={}", second_id)).at("items").as_array();
    ASSERT_FALSE(deleted.empty());
    EXPECT_EQ(deleted[0].at("action").as_string(), "local_post.delete");
    EXPECT_EQ(deleted[0].at("before").at("copied_from_id").as_int64(), source) << "the log keeps what a deleted copy corrected";
    ASSERT_EQ(del_current(std::format("/api/local-posts/{}", first_id)).status, 204u);
    EXPECT_TRUE(copies(source).empty());

    // A post that was copied may be deleted while it is a draft; its copy keeps its content and loses the link.
    const auto copy = copy_of(source).at("id").as_int64();
    ASSERT_EQ(del_current(std::format("/api/local-posts/{}", source)).status, 204u);
    const auto orphan = read(std::format("/api/local-posts/{}", copy));
    EXPECT_TRUE(orphan.at("copied_from_id").is_null());
    EXPECT_EQ(orphan.at("summary").as_string(), "Fall specials start Monday.");
    EXPECT_EQ(orphan.at("status").as_string(), "draft");
    EXPECT_EQ(count("jobs"), 0) << "nothing about the link goes to Google";
}

TEST_F(LocalPosts, ACopyOfACopyNamesTheCopyAndAPostAtGoogleListsItsCopies) {
    const auto at_google = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state",
                                             "'google', 'sent', " + test::content_sql(test::standard("Made at Google.")) +
                                                 ", 'accounts/111/locations/9002/localPosts/71', 'live'");
    const auto copy = json(post(std::format("/api/local-posts/{}/copy", at_google), "")).at("id").as_int64();
    const auto copy_of_copy = json(post(std::format("/api/local-posts/{}/copy", copy), ""));
    EXPECT_EQ(copy_of_copy.at("copied_from_id").as_int64(), copy) << "the post copied, not the first of the line";
    const auto source = read(std::format("/api/local-posts/{}", at_google));
    ASSERT_EQ(source.at("copies").as_array().size(), 1u);
    EXPECT_EQ(source.at("copies").as_array()[0].at("id").as_int64(), copy);
    EXPECT_EQ(source.at("status").as_string(), "sent");
    EXPECT_EQ(source.at("google_state").as_string(), "live") << "copying changes nothing about the post at Google";
}

TEST_F(LocalPosts, APostTheSyncFoundAndADraftWrittenNewHaveNoLinks) {
    const auto made = test::make_local_post("111", "9002", "777", "Now open late on Fridays.");
    await(db().tx([&](pqxx::work& tx) { repo::store_local_posts(tx, buffet_, {made}, clock_.now()); }));
    const auto found = value<std::int64_t>("SELECT id FROM local_posts WHERE google_resource_name = 'accounts/111/locations/9002/localPosts/777'");
    const auto written = post(std::format("/api/locations/{}/local-posts", spa_), kStandard);
    ASSERT_EQ(written.status, 201u) << written.body;
    EXPECT_TRUE(json(written).at("copied_from_id").is_null());
    EXPECT_TRUE(json(written).at("copies").as_array().empty());
    for (const auto id : {found, json(written).at("id").as_int64()}) {
        const auto shown = read(std::format("/api/local-posts/{}", id));
        EXPECT_TRUE(shown.at("copied_from_id").is_null()) << id;
        EXPECT_TRUE(shown.at("copies").is_array()) << id;
        EXPECT_TRUE(shown.at("copies").as_array().empty()) << id;
    }
}

// ---- an edit of a post that is at Google (D-099) --------------------------------------------------------

namespace {

class LocalPostEdits : public LocalPosts {
protected:
    // A post Google has, made in its own interface, with a button.
    std::int64_t at_google(const std::string& summary = "Open late on Fridays.") {
        auto content = test::standard(summary);
        content.call_to_action = domain::LocalPostCallToAction{.action_type = "learn_more", .url = "https://example.com/hours"};
        return insert_local_post(spa_, "origin, status, content, google_resource_name, google_state",
                                 std::format("'google', 'sent', {}, 'accounts/111/locations/9001/localPosts/{}', 'live'", test::content_sql(content),
                                             ++google_ids_));
    }
    // The post's content as the API shows it, with `members` in place of its own: what the app sends as an edit.
    std::string edit_body(std::int64_t id, std::string_view members) {
        auto content = boost::json::parse(content_of(read(std::format("/api/local-posts/{}", id)))).as_object();
        for (const auto& member : boost::json::parse(members).as_object()) content[member.key()] = member.value();
        return boost::json::serialize(content);
    }
    // The body of a PUT: that content.
    std::string edit_request(std::int64_t id, std::string_view members) {
        return boost::json::serialize(boost::json::object{{"content", boost::json::parse(edit_body(id, members))}});
    }
    // The tag of the post as just read, which says what the person had in front of them (D-108).
    Headers seen(std::int64_t id) { return if_match(etag(std::format("/api/local-posts/{}", id), browser_)); }
    // A PUT of an edit written from the post as just read.
    http::Response put_edit(std::int64_t id, std::string_view members) { return put(target(id), edit_request(id, members), seen(id)); }
    static std::string target(std::int64_t id) { return std::format("/api/local-posts/{}/edit", id); }
};

}  // namespace

TEST_F(LocalPostEdits, AnEditIsWrittenReplacedAndApprovedThroughTheApi) {
    exec("UPDATE system_settings SET posting_enabled = true");
    const auto id = at_google();
    EXPECT_TRUE(read(std::format("/api/local-posts/{}", id)).at("edit").is_null());

    const auto written = put_edit(id, R"({"summary": "Open late on Saturdays."})");
    ASSERT_EQ(written.status, 200u) << written.body;
    const auto shown = json(written);
    const auto& edit = shown.at("edit");
    EXPECT_EQ(edit.at("status").as_string(), "draft");
    EXPECT_TRUE(edit.at("status_reason").is_null());
    EXPECT_EQ(edit.at("written_by").as_string(), "staff@heyponi.com");
    EXPECT_FALSE(edit.at("written_at").as_string().empty());
    EXPECT_TRUE(edit.at("decided_by").is_null());
    EXPECT_TRUE(edit.at("decided_at").is_null());
    EXPECT_EQ(edit.at("checks").as_array().size(), 12u);
    for (const auto& check : edit.at("checks").as_array()) EXPECT_TRUE(check.at("passed").as_bool()) << check.at("name").as_string();
    // The edit's content is a whole LocalPostContent, the body an approval sends back.
    EXPECT_EQ(edit.at("content").as_object().size(), 8u);
    EXPECT_EQ(edit.at("content").at("summary").as_string(), "Open late on Saturdays.");
    EXPECT_EQ(edit.at("content").at("call_to_action").at("url").as_string(), "https://example.com/hours");
    EXPECT_EQ(edit.as_object().size(), 10u)
        << "content, fields, media, checks, status, status_reason, written_by, written_at, decided_by, decided_at";
    // What the edit changes, by the names of the content's members, and what the post would show with it.
    EXPECT_EQ(edit.at("fields"), boost::json::parse(R"(["summary"])"));
    EXPECT_TRUE(edit.at("media").as_array().empty());
    // The post itself is as it was: what Google has, and its tag with it.
    EXPECT_EQ(json(written).at("summary").as_string(), "Open late on Fridays.");
    EXPECT_EQ(header(written, "ETag"), etag(std::format("/api/local-posts/{}", id), browser_));
    EXPECT_EQ(json(written).at("status").as_string(), "sent");
    EXPECT_TRUE(json(written).at("edited_by").is_null());
    // Everyone who reads the post or the list sees that an edit is open, and by whom.
    EXPECT_EQ(read("/api/local-posts").at("items").at(0).at("edit").at("written_by").as_string(), "staff@heyponi.com");

    // Sent again, it replaces the draft.
    const auto replaced = put_edit(id, R"({"summary": "Open late on Sundays.", "call_to_action": null})");
    ASSERT_EQ(replaced.status, 200u) << replaced.body;
    EXPECT_EQ(json(replaced).at("edit").at("content").at("summary").as_string(), "Open late on Sundays.");
    EXPECT_TRUE(json(replaced).at("edit").at("content").at("call_to_action").is_null());
    EXPECT_EQ(json(replaced).at("edit").at("fields"), boost::json::parse(R"(["summary", "call_to_action"])"));
    EXPECT_EQ(count("local_post_edits"), 1);

    // The approval carries the edit's content as the person read it.
    const auto stale = post(target(id) + "/approve", boost::json::serialize(edit.at("content")));
    EXPECT_EQ(stale.status, 409u);
    EXPECT_EQ(error_code(stale), "local_post_changed");
    const auto approved = post(target(id) + "/approve", boost::json::serialize(json(replaced).at("edit").at("content")));
    ASSERT_EQ(approved.status, 202u) << approved.body;
    EXPECT_EQ(json(approved).at("edit").at("status").as_string(), "approved");
    EXPECT_EQ(json(approved).at("edit").at("decided_by").as_string(), "staff@heyponi.com");
    EXPECT_FALSE(json(approved).at("edit").at("decided_at").is_null());
    EXPECT_EQ(json(approved).at("summary").as_string(), "Open late on Fridays.") << "nothing has changed at Google yet";
    EXPECT_EQ(count("jobs WHERE kind = 'local_posts.edit'"), 1);
    EXPECT_EQ(count("jobs"), 1) << "and nothing else is queued";

    // On its way, it is neither replaced, nor discarded, nor approved again.
    EXPECT_EQ(error_code(put_edit(id, R"({"summary": "Too late."})")), "local_post_edit_not_open");
    EXPECT_EQ(error_code(del(target(id))), "local_post_edit_not_open");
    EXPECT_EQ(error_code(post(target(id) + "/approve", boost::json::serialize(json(replaced).at("edit").at("content")))), "local_post_edit_not_open");
    // The draft's own route still does not take a post that is at Google.
    const auto post_path = std::format("/api/local-posts/{}", id);
    EXPECT_EQ(error_code(put(post_path + "/content", kStandard, if_match(etag(post_path, browser_)))), "local_post_not_open");

    // The post's page shows who did what, newest first.
    const auto log = read(std::format("/api/audit-log?object_type=local_post&object_id={}", id)).at("items").as_array();
    ASSERT_EQ(log.size(), 3u);
    EXPECT_EQ(log[0].at("action").as_string(), "local_post.edit_approve");
    EXPECT_EQ(log[0].at("after").at("edit").at("summary").as_string(), "Open late on Sundays.") << "what was approved is kept";
    EXPECT_EQ(log[0].at("after").at("fields"), boost::json::parse(R"(["summary", "call_to_action"])"));
    EXPECT_EQ(log[1].at("action").as_string(), "local_post.edit_write");
    EXPECT_EQ(log[1].at("before").at("edit").at("summary").as_string(), "Open late on Saturdays.");
    EXPECT_EQ(log[2].at("action").as_string(), "local_post.edit_write");
    EXPECT_EQ(log[2].at("actor").as_string(), "staff@heyponi.com");
}

TEST_F(LocalPostEdits, TheSnapshotIsTakenOnEverySave) {
    // What Google shows is kept with every save of the edit, also one that says what the edit already said (D-114 point 4).
    const auto id = at_google();
    const auto shows = [&](std::string_view items) {
        exec(std::format("UPDATE local_posts SET google_media_names = ARRAY[{}]::text[] WHERE id = {}", items, id));
    };
    const auto snapshot = [&] {
        return value<std::string>(std::format("SELECT array_to_json(base_google_media_names)::text FROM local_post_edits WHERE local_post_id = {}", id));
    };
    shows("'accounts/111/locations/9001/media/localPosts/MADEUP1'");
    const auto first = put_edit(id, R"({"summary": "Open late on Saturdays."})");
    ASSERT_EQ(first.status, 200u) << first.body;
    EXPECT_EQ(snapshot(), R"(["accounts/111/locations/9001/media/localPosts/MADEUP1"])");

    // A read brings other items; the same content saved again takes them.
    shows("'accounts/111/locations/9001/media/localPosts/MADEUP2', 'accounts/111/locations/9001/media/localPosts/MADEUP3'");
    const auto second = put_edit(id, R"({"summary": "Open late on Saturdays."})");
    ASSERT_EQ(second.status, 200u) << second.body;
    EXPECT_EQ(snapshot(), R"(["accounts/111/locations/9001/media/localPosts/MADEUP2","accounts/111/locations/9001/media/localPosts/MADEUP3"])");
    EXPECT_FALSE(json(second).as_object().contains("google_media_names")) << "the API does not show it";
}

TEST_F(LocalPostEdits, AnEditIsDiscardedAndTheAuditLogKeepsWhatItSaid) {
    const auto id = at_google();
    ASSERT_EQ(put_edit(id, R"({"summary": "Open late on Saturdays."})").status, 200u);
    const auto discarded = del(target(id));
    ASSERT_EQ(discarded.status, 204u) << discarded.body;
    EXPECT_TRUE(discarded.body.empty());
    const auto after = read(std::format("/api/local-posts/{}", id));
    EXPECT_TRUE(after.at("edit").is_null());
    EXPECT_EQ(after.at("summary").as_string(), "Open late on Fridays.");
    EXPECT_EQ(after.at("status").as_string(), "sent") << "the post is not deleted, and nothing at Google is touched";
    const auto again = del(target(id));
    EXPECT_EQ(again.status, 409u);
    EXPECT_EQ(error_code(again), "local_post_edit_not_open");
    const auto log = read(std::format("/api/audit-log?object_type=local_post&object_id={}", id)).at("items").as_array();
    ASSERT_EQ(log.size(), 2u);
    EXPECT_EQ(log[0].at("action").as_string(), "local_post.edit_discard");
    EXPECT_EQ(log[0].at("before").at("edit").at("summary").as_string(), "Open late on Saturdays.");
    EXPECT_EQ(count("jobs"), 0) << "nothing goes to Google";
}

TEST_F(LocalPostEdits, WhatAnEditMayNotBeIsRefusedWithAnAnswerThatSaysWhy) {
    const auto id = at_google();
    const auto refused = [&](std::string body) {
        const auto response = put(target(id), std::move(body), seen(id));
        EXPECT_EQ(response.status, 400u) << response.body;
        return response.status == 400 ? std::string(json(response).at("error").at("message").as_string()) : std::string{};
    };
    // The body is read strictly (D-092): the content, whole, and nothing else.
    EXPECT_THAT(refused("[]"), testing::HasSubstr("JSON object"));
    EXPECT_THAT(refused(edit_body(id, "{}")), testing::HasSubstr("topic_type")) << "a bare content, as the draft's route takes it, is not this body";
    const auto content = boost::json::parse(edit_body(id, "{}"));
    EXPECT_THAT(refused(boost::json::serialize(boost::json::object{{"content", content}, {"based_on", content}})), testing::HasSubstr("based_on"))
        << "what the person was looking at is the If-Match";
    EXPECT_THAT(refused(edit_request(id, R"({"edited_by": "someone"})")), testing::HasSubstr("edited_by"));
    EXPECT_THAT(refused(edit_request(id, R"({"summary": null})")), testing::HasSubstr("summary"));
    // What is not a post at all, as for a draft.
    EXPECT_THAT(refused(edit_request(id, R"({"topic_type": "alert"})")), testing::HasSubstr("topic_type"));
    EXPECT_THAT(refused(edit_request(id, R"({"media_ids": [42]})")), testing::HasSubstr("media_ids"));
    // What an edit does not change: a 400 that names the member.
    EXPECT_THAT(refused(edit_request(id, R"({"scheduled_time": "2026-12-19T17:00:00Z"})")), testing::HasSubstr("\"scheduled_time\""));
    EXPECT_THAT(refused(edit_request(id, R"({"topic_type": "event", "call_to_action": null,
        "event": {"title": "Open house", "schedule": {"start_date": "2026-12-19", "start_time": "10:00", "end_date": "2026-12-19",
                                                       "end_time": "16:00"}, "recurrence": null}})")),
                testing::HasSubstr("\"topic_type\""));
    EXPECT_EQ(count("local_post_edits"), 0);

    // A post that cannot have an edit, a post that does not exist, and a caller who is not signed in.
    const auto a_draft = draft(spa_, "Never sent.");
    const auto not_at_google = put_edit(a_draft, R"({"summary": "Changed."})");
    EXPECT_EQ(not_at_google.status, 409u);
    EXPECT_EQ(error_code(not_at_google), "local_post_not_editable");
    const auto removal = at_google("To be removed.");
    ASSERT_EQ(post(std::format("/api/local-posts/{}/remove", removal), "").status, 202u);
    EXPECT_EQ(error_code(put_edit(removal, R"({"summary": "Too late."})")), "local_post_not_editable");
    switch_location(buffet_, false);
    const auto off = insert_local_post(buffet_, "origin, status, content, google_resource_name, google_state",
                                       "'google', 'sent', " + test::content_sql(test::standard("Switched off.")) +
                                           ", 'accounts/111/locations/9002/localPosts/900', 'live'");
    EXPECT_EQ(error_code(put_edit(off, R"({"summary": "Changed."})")), "location_not_synced");
    // Without the tag of the post the person read, and written from a post that is not the post as it is now
    // (a sync stored what Google has since): refused, and nothing is stored (D-108).
    const auto body = edit_body(id, R"({"summary": "Open late on Saturdays."})");
    const auto request = edit_request(id, R"({"summary": "Open late on Saturdays."})");
    const auto without_tag = put(target(id), request);
    EXPECT_EQ(without_tag.status, 428u) << without_tag.body;
    EXPECT_EQ(error_code(without_tag), "precondition_required");
    const auto read_tag = seen(id);
    exec(std::format(R"(UPDATE local_posts SET content = jsonb_set(content, '{{summary}}', '"Open late at Google."') WHERE id = {})", id));
    const auto changed_since = put(target(id), request, read_tag);
    EXPECT_EQ(changed_since.status, 412u) << changed_since.body;
    EXPECT_EQ(error_code(changed_since), "precondition_failed");
    EXPECT_EQ(put("/api/local-posts/999999/edit", request).status, 404u);
    EXPECT_EQ(del("/api/local-posts/999999/edit").status, 404u);
    EXPECT_EQ(post("/api/local-posts/999999/edit/approve", body).status, 404u);
    EXPECT_EQ(put("/api/local-posts/x/edit", request).status, 404u);
    EXPECT_EQ(call(verb::put, target(id), {}, request).status, 401u) << "nobody writes an edit without signing in";
    EXPECT_EQ(call(verb::delete_, target(id)).status, 401u);
    EXPECT_EQ(call(verb::post, target(id) + "/approve", {}, body).status, 401u);
    EXPECT_EQ(call(verb::put, target(id), {.cookie = browser_.cookie, .csrf = ""}, request).status, 403u) << "a change needs the CSRF token";
    EXPECT_EQ(call(verb::post, target(id) + "/approve", {.cookie = browser_.cookie, .csrf = ""}, body).status, 403u);
    EXPECT_EQ(count("local_post_edits"), 0);
    EXPECT_EQ(count("audit_log WHERE action LIKE 'local_post.edit%'"), 0) << "a refused request leaves no entry";
}

TEST_F(LocalPostEdits, AnApprovalIsRefusedWhilePostingIsOffForAFailedCheckAndForNothingToSend) {
    const auto id = at_google();
    const auto body = edit_body(id, R"({"summary": "Open late on Saturdays."})");
    ASSERT_EQ(put_edit(id, R"({"summary": "Open late on Saturdays."})").status, 200u)
        << "an edit is written whatever the switches say";
    const auto off = post(target(id) + "/approve", body);
    EXPECT_EQ(off.status, 409u);
    EXPECT_EQ(error_code(off), "posting_disabled") << "posting is off after installation, for an edit as for a post";
    EXPECT_EQ(count("jobs"), 0);
    EXPECT_EQ(count("audit_log WHERE action = 'local_post.edit_approve'"), 0);

    exec("UPDATE system_settings SET posting_enabled = true");
    // A check that fails is stored with the edit and says what was found.
    const auto with_phone = put_edit(id, R"({"summary": "Call (212) 555-0100 to book."})");
    ASSERT_EQ(with_phone.status, 200u);
    bool phone_failed = false;
    for (const auto& check : json(with_phone).at("edit").at("checks").as_array()) {
        if (check.at("name").as_string() == "no_phone") phone_failed = !check.at("passed").as_bool() && !check.at("detail").as_string().empty();
    }
    EXPECT_TRUE(phone_failed);
    EXPECT_EQ(error_code(post(target(id) + "/approve", boost::json::serialize(json(with_phone).at("edit").at("content")))), "checks_failed");

    // An edit that says what the post says has nothing to send.
    const auto same = edit_body(id, "{}");
    const auto saved = put_edit(id, "{}");
    ASSERT_EQ(saved.status, 200u);
    EXPECT_TRUE(json(saved).at("edit").at("fields").as_array().empty());
    const auto unchanged = post(target(id) + "/approve", same);
    EXPECT_EQ(unchanged.status, 409u);
    EXPECT_EQ(error_code(unchanged), "local_post_edit_unchanged");
    // No edit at all.
    ASSERT_EQ(del(target(id)).status, 204u);
    EXPECT_EQ(error_code(post(target(id) + "/approve", same)), "local_post_edit_not_open");
    EXPECT_EQ(count("jobs"), 0);
}

TEST_F(LocalPostEdits, TheAppWritesAndDiscardsAnEditWithItsToken) {
    const auto id = at_google();
    const auto body = edit_body(id, R"({"summary": "Open late on Saturdays."})");
    const auto request = edit_request(id, R"({"summary": "Open late on Saturdays."})");
    const auto token = app_sign_in(staff("phone@heyponi.com"));
    const auto written = as_app(verb::put, target(id), token, request, seen(id));
    ASSERT_EQ(written.status, 200u) << written.body;
    EXPECT_EQ(json(written).at("edit").at("written_by").as_string(), "phone@heyponi.com") << "no CSRF token, and the edit names the caller";
    EXPECT_EQ(as_app(verb::post, target(id) + "/approve", token, body).status, 409u) << "posting is off";
    EXPECT_EQ(as_app(verb::delete_, target(id), token).status, 204u);
    EXPECT_EQ(as_app(verb::put, target(id), "not-a-token", request).status, 401u);
}

TEST_F(LocalPostEdits, AnEditShowsThePhotoItBrings) {
    const auto id = at_google();
    const auto media = insert_upload({.object = "p/new.jpg"});
    const auto written = put_edit(id, std::format(R"({{"media_ids": [{}]}})", media));
    ASSERT_EQ(written.status, 200u) << written.body;
    const auto shown = json(written);
    EXPECT_EQ(shown.at("edit").at("fields"), boost::json::parse(R"(["media"])"));
    EXPECT_EQ(shown.at("edit").at("media"),
              boost::json::parse(R"([{"format": "photo", "url": "https://storage.googleapis.com/poni-public-test/p/new.jpg"}])"))
        << "the person who approves sees the file, not only its id";
    EXPECT_TRUE(shown.at("media").as_array().empty()) << "the post itself shows what it shows at Google";
}

TEST_F(LocalPostEdits, AgainstTheGoogleMockNoEditIsWrittenOrApproved) {
    const auto id = at_google();
    const auto body = edit_body(id, R"({"summary": "Open late on Saturdays."})");
    const auto request = edit_request(id, R"({"summary": "Open late on Saturdays."})");
    api_options_.google_mock = true;
    build({});
    browser_ = sign_in();
    // The mock has no posts: nothing that would lead to a request about one is started.
    EXPECT_EQ(error_code(put(target(id), request)), "local_posts_unavailable");
    EXPECT_EQ(error_code(post(target(id) + "/approve", body)), "local_posts_unavailable");
    EXPECT_EQ(count("local_post_edits"), 0);
    EXPECT_EQ(count("jobs"), 0);
    // What the engine holds can still be read, with the member there.
    EXPECT_TRUE(read(std::format("/api/local-posts/{}", id)).at("edit").is_null());
}

// ---- a person's read of one post (D-114 point 3) ------------------------------------------

namespace {

using Kind = gbp::ApiError::Kind;

class LocalPostRefresh : public LocalPostEdits {
protected:
    // A post made at Google: "Google" holds it, and the engine holds it as the sync stored it.
    std::int64_t made_at_google(gbp::LocalPost made) {
        made.raw = boost::json::value_from(made);
        google_local_posts_.add("9001", made);
        store(made);
        return value<std::int64_t>(std::format("SELECT id FROM local_posts WHERE google_resource_name = '{}'", made.name));
    }
    std::int64_t made_at_google(const std::string& summary = "Open late on Fridays.") {
        return made_at_google(test::make_local_post("111", "9001", std::to_string(++google_ids_), summary));
    }
    // The engine stores a read of Google, as the sync does.
    void store(const gbp::LocalPost& read) {
        pqxx::work tx{conn()};
        repo::apply_local_post(tx, spa_, read, clock_.now());
        tx.commit();
    }

    // The post as "Google" holds it now; something changes there with `change`.
    void change_at_google(std::int64_t id, const std::function<void(gbp::LocalPost&)>& change) {
        auto* held = google_local_posts_.find(value<std::string>(std::format("SELECT google_resource_name FROM local_posts WHERE id = {}", id)));
        ASSERT_NE(held, nullptr);
        change(*held);
        held->updateTime = "2026-11-09T09:00:00Z";
        held->raw = boost::json::value_from(*held);
    }
    void gone_at_google(std::int64_t id) {
        EXPECT_TRUE(google_local_posts_.remove(value<std::string>(std::format("SELECT google_resource_name FROM local_posts WHERE id = {}", id))));
    }

    http::Response refresh(std::int64_t id) { return post(std::format("/api/local-posts/{}/refresh", id), ""); }
    // The post's whole row and its edit's, to show that nothing changed.
    std::string row(std::int64_t id) {
        return value<std::string>(std::format("SELECT row_to_json(p)::text || coalesce((SELECT row_to_json(e)::text FROM local_post_edits e "
                                              "WHERE e.local_post_id = p.id), '') FROM local_posts p WHERE p.id = {}",
                                              id));
    }
    long refreshes() { return count("audit_log WHERE action = 'local_post.refresh'"); }
    int calls() { return google_local_posts_.get_calls + google_local_posts_.list_calls; }

    // An offer made at Google, with its dates, which a draft (and so an edit) can hold.
    gbp::LocalPost an_offer() {
        auto made = test::make_local_post("111", "9001", std::to_string(++google_ids_), "Ten percent off lunch.");
        made.topicType = "OFFER";
        made.event = gbp::PostEvent{.title = "Lunch week",
                                    .schedule = gbp::TimeInterval{.startDate = gbp::Date{2026, 12, 19},
                                                                  .startTime = gbp::TimeOfDay{11, 0},
                                                                  .endDate = gbp::Date{2026, 12, 26},
                                                                  .endTime = gbp::TimeOfDay{15, 30}},
                                    .recurrenceInfo = std::nullopt};
        made.offer = gbp::PostOffer{.couponCode = "LUNCH10", .redeemOnlineUrl = std::nullopt, .termsConditions = "Dine-in only."};
        return made;
    }
};

}  // namespace

TEST_F(LocalPostRefresh, GooglesPostIsStoredAndReturned) {
    const auto id = made_at_google("Open late on Fridays.");
    change_at_google(id, [](gbp::LocalPost& p) { p.summary = "Open late on Saturdays."; });

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 200u) << answer.body;
    EXPECT_EQ(json(answer).at("id").as_int64(), id);
    EXPECT_EQ(json(answer).at("summary").as_string(), "Open late on Saturdays.");
    EXPECT_EQ(json(answer).at("status").as_string(), "sent");
    EXPECT_EQ(value<std::string>(std::format("SELECT content->>'summary' FROM local_posts WHERE id = {}", id)), "Open late on Saturdays.");
    EXPECT_EQ(google_local_posts_.get_calls, 1);
    EXPECT_EQ(google_local_posts_.list_calls, 0) << "a post Google answered with needs no list";
    EXPECT_TRUE(google_local_posts_.updates.empty() && google_local_posts_.deletes.empty() && google_local_posts_.creates.empty())
        << "nothing is written to Google";
    const auto log = read("/api/audit-log?action=local_post.refresh").at("items").as_array();
    ASSERT_EQ(log.size(), 1u);
    EXPECT_EQ(log[0].at("actor").as_string(), "staff@heyponi.com");
    EXPECT_EQ(log[0].at("object_id").as_string(), std::to_string(id));
    EXPECT_EQ(log[0].at("after").at("status").as_string(), "sent");
    EXPECT_EQ(count("jobs"), 0) << "nothing is queued";
    EXPECT_EQ(count("local_posts"), 1);
}

// The edit form is built from the refresh's answer, and its tag is the one the edit is saved against.
TEST_F(LocalPostRefresh, AnEditIsSavedAgainstTheTagOfTheRefreshItWasWrittenFrom) {
    const auto id = made_at_google("Open late on Fridays.");
    const auto opened = seen(id);
    const auto from_opened = edit_request(id, R"({"language_code": "es"})");
    // A sync stores a change made at Google after the person's read.
    change_at_google(id, [](gbp::LocalPost& p) { p.summary = "Open late on Saturdays."; });
    store(*google_local_posts_.find(value<std::string>(std::format("SELECT google_resource_name FROM local_posts WHERE id = {}", id))));
    const auto stale = put(target(id), from_opened, opened);
    EXPECT_EQ(stale.status, 412u) << "or the old text would count as a change of this person's";
    EXPECT_EQ(error_code(stale), "precondition_failed");
    EXPECT_EQ(count("local_post_edits"), 0);
    EXPECT_EQ(count("audit_log WHERE action LIKE 'local_post.edit%'"), 0);

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 200u) << answer.body;
    const auto tag = header(answer, "ETag");
    EXPECT_EQ(tag, etag(std::format("/api/local-posts/{}", id), browser_));
    const auto request = edit_request(id, R"({"language_code": "es"})");
    const auto saved = put(target(id), request, if_match(tag));
    ASSERT_EQ(saved.status, 200u) << saved.body;
    EXPECT_EQ(header(saved, "ETag"), tag) << "a stored edit does not change the post's content";
    EXPECT_EQ(json(saved).at("edit").at("fields"), boost::json::parse(R"(["language_code"])"));
    EXPECT_EQ(json(saved).at("edit").at("content").at("summary").as_string(), "Open late on Saturdays.");
}

TEST_F(LocalPostRefresh, AnOpenEditShowsThePostAsItIsNow) {
    const auto id = made_at_google(an_offer());
    const auto written = put_edit(id, R"({"summary": "Fifteen percent off lunch."})");
    ASSERT_EQ(written.status, 200u) << written.body;
    const auto edit_before = value<std::string>("SELECT row_to_json(e)::text FROM local_post_edits e");
    change_at_google(id, [](gbp::LocalPost& p) { p.offer->termsConditions = "Dine-in and takeaway."; });

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 200u) << answer.body;
    const auto shown = json(answer);
    EXPECT_EQ(shown.at("offer").at("terms_conditions").as_string(), "Dine-in and takeaway.");
    EXPECT_EQ(shown.at("summary").as_string(), "Ten percent off lunch.") << "the post is what Google has";
    const auto& edit = shown.at("edit");
    EXPECT_EQ(edit.at("content").at("offer").at("terms_conditions").as_string(), "Dine-in and takeaway.") << "the edit lies over the post as it is now";
    EXPECT_EQ(edit.at("content").at("summary").as_string(), "Fifteen percent off lunch.");
    EXPECT_EQ(edit.at("fields"), boost::json::parse(R"(["summary"])"));
    EXPECT_EQ(value<std::string>("SELECT row_to_json(e)::text FROM local_post_edits e"), edit_before) << "the edit's row is not touched";
}

TEST_F(LocalPostRefresh, NotFoundAndAListWithoutItMarksItRemoved) {
    const auto id = made_at_google();
    gone_at_google(id);

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 200u) << answer.body;
    EXPECT_EQ(json(answer).at("status").as_string(), "removed");
    EXPECT_EQ(status_of(id), "removed");
    EXPECT_EQ(google_local_posts_.get_calls, 1);
    EXPECT_EQ(google_local_posts_.list_calls, 1) << "the NOT_FOUND is confirmed by the location's list";
    EXPECT_EQ(count("audit_log WHERE action = 'local_post.gone_at_google' AND actor_type = 'system'"), 1);
    EXPECT_EQ(refreshes(), 1);
    EXPECT_TRUE(google_local_posts_.deletes.empty());
}

TEST_F(LocalPostRefresh, ARemovedPostIsReturnedWithoutAskingGoogle) {
    const auto id = made_at_google();
    {
        pqxx::work tx{conn()};
        ASSERT_TRUE(repo::mark_local_post_removed(tx, id, clock_.now()));
        tx.commit();
    }
    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 200u) << answer.body;
    EXPECT_EQ(json(answer).at("status").as_string(), "removed");
    EXPECT_EQ(header(answer, "ETag"), etag(std::format("/api/local-posts/{}", id), browser_)) << "the same tag as any answer with the post";
    EXPECT_EQ(calls(), 0);
    EXPECT_EQ(refreshes(), 0) << "nothing was read, so nothing is recorded";
}

TEST_F(LocalPostRefresh, NotFoundWhileTheListFailsChangesNothing) {
    const auto id = made_at_google();
    gone_at_google(id);
    google_local_posts_.fail_list = gbp::ApiError{Kind::unavailable, 503, "HTTP 503 UNAVAILABLE"};
    const auto before = row(id);

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 502u) << answer.body;
    EXPECT_EQ(error_code(answer), "local_post_unreadable");
    EXPECT_THAT(error_message(answer), testing::Not(testing::HasSubstr("503"))) << "Google's own words stay in the log";
    EXPECT_EQ(row(id), before);
    EXPECT_EQ(refreshes(), 0);
    EXPECT_EQ(count("audit_log WHERE action = 'local_post.gone_at_google'"), 0);
}

TEST_F(LocalPostRefresh, NotFoundWhileTheListStillHoldsItChangesNothing) {
    const auto id = made_at_google();
    google_local_posts_.fail_get = test::FakeLocalPosts::not_found();
    const auto before = row(id);

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 502u) << answer.body;
    EXPECT_EQ(error_code(answer), "local_post_unreadable");
    EXPECT_EQ(google_local_posts_.list_calls, 1);
    EXPECT_EQ(row(id), before);
    EXPECT_EQ(status_of(id), "sent");
    EXPECT_EQ(refreshes(), 0);
}

TEST_F(LocalPostRefresh, ATimeoutOrAnErrorOfGooglesChangesNothing) {
    const auto id = made_at_google();
    const auto before = row(id);
    const auto expect_unread = [&](const std::string& what) {
        const auto answer = refresh(id);
        EXPECT_EQ(answer.status, 502u) << what << ": " << answer.body;
        EXPECT_EQ(error_code(answer), "local_post_unreadable") << what;
        EXPECT_EQ(row(id), before) << what;
    };
    google_local_posts_.get_times_out = true;
    expect_unread("a timeout");
    google_local_posts_.get_times_out = false;
    google_local_posts_.fail_get = gbp::ApiError{Kind::unavailable, 500, "HTTP 500 INTERNAL"};
    expect_unread("a 500");
    google_local_posts_.fail_get = gbp::ApiError{Kind::permission_denied, 403, "HTTP 403 PERMISSION_DENIED"};
    expect_unread("a 403");
    google_local_posts_.fail_get = gbp::ApiError{Kind::rate_limited, 429, "HTTP 429 RESOURCE_EXHAUSTED"};
    expect_unread("a 429");
    EXPECT_EQ(google_local_posts_.get_calls, 4);
    EXPECT_EQ(google_local_posts_.list_calls, 0) << "only a NOT_FOUND asks the list";
    EXPECT_EQ(refreshes(), 0);
}

TEST_F(LocalPostRefresh, AnAnswerAboutAnotherPostIsNotStored) {
    const auto id = made_at_google();
    // "Google" answers the get with a post of the same id at another location.
    auto stray = test::make_local_post("111", "9002", std::to_string(google_ids_), "A post of another location.");
    stray.raw = boost::json::value_from(stray);
    google_local_posts_.posts["9001"].clear();
    google_local_posts_.posts["9001"].push_back(stray);
    const auto before = row(id);

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 502u) << answer.body;
    EXPECT_EQ(error_code(answer), "local_post_unreadable");
    EXPECT_EQ(count("local_posts"), 1) << "no row is made for the post Google named";
    EXPECT_EQ(row(id), before);
    EXPECT_EQ(refreshes(), 0);
}

TEST_F(LocalPostRefresh, APostWithoutANameAtGoogleIsRefused) {
    const auto a_draft = draft(spa_, "Never sent.");
    const auto never = refresh(a_draft);
    EXPECT_EQ(never.status, 409u);
    EXPECT_EQ(error_code(never), "local_post_not_at_google");
    EXPECT_EQ(error_message(never), "Google does not have this post, so there is nothing to read there.");

    const auto open = refresh(in_status("unknown"));
    EXPECT_EQ(open.status, 409u);
    EXPECT_EQ(error_code(open), "local_post_not_at_google");
    EXPECT_EQ(error_message(open), "It is not known yet whether Google has this post, so there is nothing to read there. Try again in a few minutes.");
    EXPECT_EQ(calls(), 0);
    EXPECT_EQ(refreshes(), 0);
}

TEST_F(LocalPostRefresh, ANameOfAnotherLocationIsRefused) {
    const auto id = insert_local_post(spa_, "origin, status, content, google_resource_name, google_state",
                                      "'google', 'sent', " + test::content_sql(test::standard("Made at Google.")) +
                                          ", 'accounts/111/locations/9002/localPosts/888', 'live'");
    const auto answer = refresh(id);
    EXPECT_EQ(answer.status, 409u);
    EXPECT_EQ(error_code(answer), "local_post_not_at_google");
    EXPECT_THAT(error_message(answer), testing::HasSubstr("not one of its location's"));
    EXPECT_EQ(calls(), 0);
}

TEST_F(LocalPostRefresh, ALocationSwitchedOffOrWithoutAccessIsRefused) {
    const auto id = made_at_google();
    switch_location(spa_, false);
    const auto off = refresh(id);
    EXPECT_EQ(off.status, 409u);
    EXPECT_EQ(error_code(off), "location_not_synced");

    switch_location(spa_, true);
    exec(std::format("UPDATE locations SET access_status = 'lost' WHERE id = {}", spa_));
    const auto lost = refresh(id);
    EXPECT_EQ(lost.status, 409u);
    EXPECT_EQ(error_code(lost), "location_not_synced");
    EXPECT_EQ(calls(), 0);
    EXPECT_EQ(refreshes(), 0);
}

TEST_F(LocalPostRefresh, AgainstTheMockItIsNotOffered) {
    const auto id = made_at_google();
    api_options_.google_mock = true;
    build({});
    browser_ = sign_in();
    EXPECT_EQ(refresh(999999).status, 404u);
    const auto refused = refresh(id);
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "local_posts_unavailable");
    EXPECT_EQ(calls(), 0);
}

TEST_F(LocalPostRefresh, AnUnknownIdIsNotFound) {
    EXPECT_EQ(refresh(999999).status, 404u);
    const auto id = made_at_google();
    EXPECT_EQ(call(verb::post, std::format("/api/local-posts/{}/refresh", id)).status, 401u);
    EXPECT_EQ(call(verb::post, std::format("/api/local-posts/{}/refresh", id), {.cookie = browser_.cookie, .csrf = ""}).status, 403u)
        << "a change needs the CSRF token";
    EXPECT_EQ(calls(), 0);
}

TEST_F(LocalPostRefresh, ReadUnderTheLocationsCurrentIds) {
    // Google has the post under the location's account now; the engine stored it under an account the location has left.
    auto current = test::make_local_post("111", "9001", std::to_string(++google_ids_), "Open late on Fridays.");
    current.raw = boost::json::value_from(current);
    google_local_posts_.add("9001", current);
    auto old = current;
    old.name = std::format("accounts/110/locations/9001/localPosts/{}", google_ids_);
    old.raw = boost::json::value_from(old);
    store(old);
    const auto id = value<std::int64_t>(std::format("SELECT id FROM local_posts WHERE google_resource_name = '{}'", old.name));

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 200u) << answer.body;
    EXPECT_EQ(google_local_posts_.get_calls, 1) << "asked once, under account 111: under 110 the fake knows no post";
    EXPECT_EQ(json(answer).at("google_resource_name").as_string(), current.name);
    EXPECT_EQ(count("local_posts"), 1);
}

TEST_F(LocalPostRefresh, ADraftEditStaysOnARemovedPostAndCanBeDiscarded) {
    const auto id = made_at_google();
    ASSERT_EQ(put_edit(id, R"({"summary": "Open late on Saturdays."})").status, 200u);
    gone_at_google(id);

    const auto answer = refresh(id);
    ASSERT_EQ(answer.status, 200u) << answer.body;
    EXPECT_EQ(json(answer).at("status").as_string(), "removed");
    EXPECT_EQ(json(answer).at("edit").at("status").as_string(), "draft") << "the refresh does not touch the edit";
    const auto discarded = del(target(id));
    EXPECT_EQ(discarded.status, 204u) << discarded.body;
    EXPECT_EQ(count("local_post_edits"), 0);
}
