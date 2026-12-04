// The approval-queue API through the router as main assembles it: the approval
// queue (edit, regenerate, approve, reject), escalations, notification
// rules, the delivery log and the switches. Every change is made by a
// signed-in person and lands in the audit log under their name.

#include "api_fixture.hpp"
#include "db/repo_auto_reply.hpp"
#include "db/repo_notifications.hpp"
#include "db/repo_reviews.hpp"
#include "jobs/go_live.hpp"
#include "jobs/notifications.hpp"
#include "jobs/posting.hpp"

#include <gmock/gmock.h>

#include <array>
#include <format>
#include <optional>


using namespace poni;
using namespace std::chrono_literals;
using test::FakeLlm;
using test::make_review;
using testing::HasSubstr;

namespace {

constexpr std::string_view kSevere = R"({
    "language": "en", "script": "Latn", "sentiment": "negative", "contains_complaint": true, "topics": [], "items": [],
    "severity_flags": [{"id": "injury", "evidence": "my neck has hurt for a week"}],
    "manipulation_suspected": false, "manipulation_evidence": "", "summary_en": "A guest was hurt."})";

class RepliesApi : public test::ApiTest {
protected:
    void SetUp() override {
        ApiTest::SetUp();
        pipeline_.emplace(db(), clock_, llm_, queue(), jobs::AnalysisOptions{});
        api_pipeline_ = &*pipeline_;
        api_options_.llm_providers = {"anthropic", "dashscope"};
        build({});
        browser_ = sign_in();
        gbp_.add_location("9001", "LU DREAM SPA - Chelsea");
        discover();
        spa_client_ = make_client("LU DREAM SPA");
        spa_ = link("9001", spa_client_);
        // The client is the made-up business of the spa pack in the knowledge base.
        become_test_client(spa_client_, "wellness");
        poster_.emplace(db(), clock_, gbp_, gbp_, jobs::PostingOptions{});
        notifier_.emplace(db(), clock_, jobs::NotifierOptions{.public_url = "http://localhost:5173"});
        notifier_->add_channel(channel_);
        tester_.emplace(db(), clock_, llm_);
        jobs::install(registry_, *tester_);
        jobs::install(registry_, *pipeline_);
        jobs::install(registry_, *poster_);
        jobs::install(registry_, *notifier_);
    }

    void TearDown() override {
        notifier_.reset();
        tester_.reset();
        poster_.reset();
        pipeline_.reset();
        ApiTest::TearDown();
    }

    static std::string body_of(std::string_view key, std::string_view value) {
        return boost::json::serialize(boost::json::object{{key, value}});
    }

    // A review on the fake Google and in the mirror, analyzed and drafted. Returns the draft's id.
    std::int64_t draft_for(const std::string& review_id = "r1", std::string_view stars = "FIVE",
                           std::string comment = "Lovely head spa with Eva, so relaxing!") {
        const auto review = make_review(gbp_.account_id, "9001", review_id, stars, std::move(comment), "2026-11-09T10:00:00Z", "2026-11-09T10:00:00Z");
        gbp_.put(review);
        const auto id = store_review(spa_, review);
        await(pipeline_->process(id, false, false));
        return value<std::int64_t>("SELECT id FROM reply_drafts WHERE review_id = " + std::to_string(id) + " ORDER BY id DESC LIMIT 1");
    }

    std::string text_of(std::int64_t draft_id) { return std::string(read("/api/reply-drafts/" + std::to_string(draft_id)).at("text").as_string()); }
    http::Response approve(std::int64_t draft_id) {
        return post("/api/reply-drafts/" + std::to_string(draft_id) + "/approve", body_of("text", text_of(draft_id)));
    }
    void posting(bool on) { ASSERT_EQ(patch_current("/api/system/settings", on ? R"({"posting_enabled": true})" : R"({"posting_enabled": false})").status, 200u); }

    // A location's auto reply state as the dashboard reads it: on the location (D-110).
    boost::json::value auto_reply_of(std::int64_t location) { return read("/api/locations/" + std::to_string(location)).at("auto_reply"); }

    long audited(const std::string& action) {
        return count("audit_log WHERE action = '" + action + "' AND actor_type = 'user' AND actor = 'staff@heyponi.com'");
    }

    FakeLlm llm_;
    test::FakeChannel channel_;
    std::optional<jobs::ReviewPipeline> pipeline_;
    std::optional<jobs::ReplyPoster> poster_;
    std::optional<jobs::GoLiveTester> tester_;
    std::optional<jobs::Notifier> notifier_;
};

}  // namespace

TEST_F(RepliesApi, EveryNewEndpointNeedsASessionAndEveryChangeTheCsrfToken) {
    const auto draft_id = std::to_string(draft_for());
    // The routes of this area, from the router's table: the 21 this test once named and every one added since.
    EXPECT_GE(expect_session_and_csrf({"/api/reply-drafts", "/api/escalations", "/api/users", "/api/notification", "/api/system/settings", "/ignore",
                                       "/unignore"},
                                      R"({"text": "x", "posting_enabled": true})"),
              21u);
    EXPECT_FALSE(read("/api/system/settings").at("posting_enabled").as_bool());
    EXPECT_EQ(std::string(read("/api/reply-drafts/" + draft_id).at("status").as_string()), "draft");
}

TEST_F(RepliesApi, PostingAndSendingAreOffUntilAPersonSwitchesThemOn) {
    const auto settings = read("/api/system/settings");
    EXPECT_FALSE(settings.at("posting_enabled").as_bool());
    EXPECT_FALSE(settings.at("email_sending_enabled").as_bool());

    const auto draft_id = draft_for();
    const auto refused = approve(draft_id);
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "posting_disabled");
    EXPECT_EQ(audited("draft.approve"), 0);

    posting(true);
    EXPECT_EQ(audited("posting.enabled"), 1);
    EXPECT_EQ(patch_current("/api/system/settings", R"({"posting_enabled": true})").status, 200u);
    EXPECT_EQ(audited("posting.enabled"), 1) << "no change, no entry";
    EXPECT_EQ(patch("/api/system/settings", R"({"posting_enabled": "yes"})").status, 400u);
    posting(false);
    EXPECT_EQ(audited("posting.disabled"), 1);

    // The location's own switch.
    posting(true);
    const auto location = "/api/locations/" + std::to_string(spa_);
    EXPECT_TRUE(read(location).at("posting_enabled").as_bool());
    const auto paused = patch_current(location, R"({"posting_enabled": false})");
    ASSERT_EQ(paused.status, 200u);
    EXPECT_FALSE(json(paused).at("posting_enabled").as_bool());
    EXPECT_EQ(audited("location.posting_paused"), 1);
    EXPECT_EQ(error_code(approve(draft_id)), "posting_disabled");
    EXPECT_EQ(read("/api/system/status").at("posting").at("paused_locations").as_int64(), 1);
}

TEST_F(RepliesApi, ApprovingPostsTheExactTextOnceUnderTheApproversName) {
    posting(true);
    const auto draft_id = draft_for();
    const auto path = "/api/reply-drafts/" + std::to_string(draft_id);

    EXPECT_EQ(post(path + "/approve", "{}").status, 400u);
    const auto other = post(path + "/approve", body_of("text", "Not what is stored."));
    EXPECT_EQ(other.status, 409u);
    EXPECT_EQ(error_code(other), "draft_changed");

    const auto approved = approve(draft_id);
    ASSERT_EQ(approved.status, 202u) << approved.body;
    EXPECT_EQ(json(approved).at("status").as_string(), "approved");
    EXPECT_EQ(json(approved).at("decided_by").as_string(), "staff@heyponi.com");
    EXPECT_EQ(audited("draft.approve"), 1);
    EXPECT_EQ(error_code(approve(draft_id)), "draft_not_open");
    EXPECT_EQ(error_code(patch_current(path, body_of("text", "Too late to edit this."))), "draft_not_open");
    EXPECT_EQ(error_code(post(path + "/reject", body_of("reason", "Too late."))), "draft_not_open");

    run_jobs();
    ASSERT_EQ(gbp_.puts.size(), 1u);
    auto draft = read(path);
    EXPECT_EQ(draft.at("status").as_string(), "posted");
    EXPECT_EQ(draft.at("post").at("status").as_string(), "posted");
    EXPECT_TRUE(draft.at("post").at("published_at").is_null());
    EXPECT_EQ(read("/api/system/status").at("posting").at("in_flight").as_int64(), 1);

    gbp_.publish_held();
    await(poster_->confirm());
    draft = read(path);
    EXPECT_EQ(draft.at("status").as_string(), "published");
    EXPECT_EQ(draft.at("post").at("status").as_string(), "published");
    const auto review = read("/api/reviews/" + std::to_string(draft.at("review_id").as_int64()));
    EXPECT_EQ(review.at("reply").at("origin").as_string(), "system");
    EXPECT_EQ(review.at("draft").at("status").as_string(), "published");
    EXPECT_EQ(read("/api/reviews?draft_status=published").at("total").as_int64(), 1);
    const auto status = read("/api/system/status").at("posting");
    EXPECT_EQ(status.at("published").as_int64(), 1);
    EXPECT_EQ(status.at("in_flight").as_int64(), 0);
    EXPECT_FALSE(status.at("last_posted_at").is_null());
    EXPECT_EQ(gbp_.puts.size(), 1u);
}

// D-108: a draft's text is changed only against the ETag of what the person read; the approval needs none.
TEST_F(RepliesApi, ADraftsTextIsChangedOnlyAgainstItsCurrentEtag) {
    posting(true);
    const auto draft_id = draft_for();
    const auto path = "/api/reply-drafts/" + std::to_string(draft_id);
    const auto original = text_of(draft_id);
    const auto read_tag = etag(path, browser_);

    const auto without = patch(path, body_of("text", "Thank you for coming in!"));
    EXPECT_EQ(without.status, 428u);
    EXPECT_EQ(error_code(without), "precondition_required");
    const auto changed = patch(path, body_of("text", "Thank you so much for visiting us! Eva will be delighted, and we hope to see you again soon."), if_match(read_tag));
    ASSERT_EQ(changed.status, 200u) << changed.body;
    const auto stale = patch(path, body_of("text", "Thank you for coming in!"), if_match(read_tag));
    EXPECT_EQ(stale.status, 412u);
    EXPECT_EQ(error_code(stale), "precondition_failed");
    EXPECT_EQ(patch(path, body_of("text", original), if_match(read_tag)).status, 412u) << "back to what was read is a change too";
    EXPECT_EQ(text_of(draft_id), "Thank you so much for visiting us! Eva will be delighted, and we hope to see you again soon.");
    EXPECT_EQ(audited("draft.edit"), 1);
    ASSERT_EQ(approve(draft_id).status, 202u) << "the approval carries its text, and no If-Match";
}

// D-123: every member of a PATCH is optional, so a body without `text` changes nothing; a closed draft still says so.
TEST_F(RepliesApi, APatchWithoutTextChangesNothingAndAClosedDraftIsStillAConflict) {
    posting(true);
    const auto draft_id = draft_for();
    const auto path = "/api/reply-drafts/" + std::to_string(draft_id);
    const auto original = text_of(draft_id);
    const auto read_tag = etag(path, browser_);
    const auto entries = count("audit_log");
    EXPECT_EQ(get("/api/drafts/" + std::to_string(draft_id), browser_).status, 404u) << "the old path is gone";

    EXPECT_EQ(error_code(patch(path, "{}")), "precondition_required");
    const auto unchanged = patch(path, "{}", if_match(read_tag));
    ASSERT_EQ(unchanged.status, 200u) << unchanged.body;
    EXPECT_EQ(json(unchanged).at("text").as_string(), original);
    EXPECT_EQ(header(unchanged, "ETag"), read_tag);
    EXPECT_EQ(count("audit_log"), entries) << "nothing changed, nothing recorded";
    EXPECT_EQ(patch_current(path, R"({"text": ""})").status, 400u);

    ASSERT_EQ(approve(draft_id).status, 202u);
    EXPECT_EQ(error_code(patch_current(path, "{}")), "draft_not_open") << "whatever the body";
}

TEST_F(RepliesApi, AnEditRunsTheChecksAgainAndAFailedCheckBlocksApproval) {
    posting(true);
    const auto draft_id = draft_for();
    const auto path = "/api/reply-drafts/" + std::to_string(draft_id);
    const auto original = text_of(draft_id);

    EXPECT_EQ(patch_current(path, R"({"text": "   "})").status, 400u);
    EXPECT_EQ(patch(path, R"({"text": 5})").status, 400u);
    EXPECT_EQ(patch("/api/reply-drafts/999999", body_of("text", "Hello there, thank you.")).status, 404u);

    const auto edited = patch_current(path, body_of("text", "Thank you so much! Call us on 212-555-0143 to book your next head spa with Eva."));
    ASSERT_EQ(edited.status, 200u) << edited.body;
    const auto draft = json(edited);
    EXPECT_EQ(draft.at("edited_by").as_string(), "staff@heyponi.com");
    EXPECT_EQ(draft.at("generated_text").as_string(), original);
    bool phone_failed = false;
    for (const auto& check : draft.at("checks").as_array()) {
        if (check.at("name").as_string() == "no_phone") phone_failed = !check.at("passed").as_bool();
    }
    EXPECT_TRUE(phone_failed);
    const auto blocked = approve(draft_id);
    EXPECT_EQ(blocked.status, 409u);
    EXPECT_EQ(error_code(blocked), "checks_failed");
    EXPECT_EQ(audited("draft.edit"), 1);

    ASSERT_EQ(patch_current(path, body_of("text", "Thank you so much for visiting us! Eva will be delighted, and we hope to see you again soon.")).status, 200u);
    ASSERT_EQ(approve(draft_id).status, 202u);
    run_jobs();
    ASSERT_EQ(gbp_.puts.size(), 1u);
    EXPECT_EQ(gbp_.puts[0].comment, "Thank you so much for visiting us! Eva will be delighted, and we hope to see you again soon.");
}

TEST_F(RepliesApi, RejectingNeedsAReasonAndEndsTheDraft) {
    posting(true);
    const auto draft_id = draft_for();
    const auto path = "/api/reply-drafts/" + std::to_string(draft_id);
    EXPECT_EQ(post(path + "/reject", "{}").status, 400u);
    EXPECT_EQ(post(path + "/reject", body_of("reason", "  ")).status, 400u);
    const auto rejected = post(path + "/reject", body_of("reason", "The owner answers this guest herself."));
    ASSERT_EQ(rejected.status, 200u) << rejected.body;
    EXPECT_EQ(json(rejected).at("status").as_string(), "rejected");
    EXPECT_EQ(json(rejected).at("status_reason").as_string(), "The owner answers this guest herself.");
    EXPECT_EQ(audited("draft.reject"), 1);
    EXPECT_EQ(error_code(approve(draft_id)), "draft_not_open");
    run_jobs();
    EXPECT_TRUE(gbp_.puts.empty());
    EXPECT_EQ(read("/api/reviews?draft_status=draft").at("total").as_int64(), 0);
    EXPECT_EQ(read("/api/reviews?draft_status=rejected").at("total").as_int64(), 1);
}

TEST_F(RepliesApi, RegeneratingWritesANewDraftWithTheStaffInstructions) {
    posting(true);
    const auto draft_id = draft_for();
    const auto path = "/api/reply-drafts/" + std::to_string(draft_id);
    EXPECT_EQ(post(path + "/regenerate", "{}").status, 400u);
    EXPECT_EQ(post(path + "/regenerate", body_of("instructions", " ")).status, 400u);

    llm_.requests.clear();
    llm_.generator = FakeLlm::always(R"({"reply": "Thank you! Eva says hello, and your next head spa is waiting whenever you are.",
        "language": "en", "script": "Latn", "manipulation_suspected": false})");
    const auto regenerated = post(path + "/regenerate", body_of("instructions", "Mention Eva by name and keep it to two sentences."));
    ASSERT_EQ(regenerated.status, 201u) << regenerated.body;
    const auto fresh = json(regenerated);
    EXPECT_NE(fresh.at("id").as_int64(), draft_id);
    EXPECT_EQ(fresh.at("status").as_string(), "draft");
    EXPECT_EQ(fresh.at("text").as_string(), "Thank you! Eva says hello, and your next head spa is waiting whenever you are.");
    EXPECT_EQ(fresh.at("instructions").as_string(), "Mention Eva by name and keep it to two sentences.");
    EXPECT_EQ(fresh.at("created_by").as_string(), "staff@heyponi.com");
    // A draft shaped by a person's words always waits for a person, also once auto reply exists.
    EXPECT_EQ(fresh.at("route").as_string(), "approval_queue");
    EXPECT_EQ(read(path).at("status").as_string(), "superseded");
    EXPECT_EQ(audited("draft.regenerate"), 1);

    // Only the generator ran, the instructions are in the system message, and the review is still only in the data block.
    ASSERT_EQ(llm_.requests.size(), 1u);
    EXPECT_EQ(llm_.requests[0].task, "generator");
    EXPECT_THAT(llm_.requests[0].messages[0].content, HasSubstr("Mention Eva by name and keep it to two sentences."));
    EXPECT_THAT(llm_.requests[0].messages[0].content, testing::Not(HasSubstr("Lovely head spa")));
    EXPECT_THAT(llm_.requests[0].messages[1].content, HasSubstr("Lovely head spa"));
    EXPECT_EQ(count("notification_deliveries WHERE event_type = 'approval_needed'"), 1) << "the person who asked needs no mail about it";

    // The old draft can't be acted on any more; the new one can.
    EXPECT_EQ(error_code(post(path + "/regenerate", body_of("instructions", "Again."))), "draft_not_open");
    ASSERT_EQ(approve(fresh.at("id").as_int64()).status, 202u);
    run_jobs();
    ASSERT_EQ(gbp_.puts.size(), 1u);
    EXPECT_EQ(gbp_.puts[0].comment, "Thank you! Eva says hello, and your next head spa is waiting whenever you are.");
}

TEST_F(RepliesApi, AModelThatDoesNotAnswerLeavesTheDraftAsItWas) {
    const auto draft_id = draft_for();
    const auto path = "/api/reply-drafts/" + std::to_string(draft_id);
    const auto before = text_of(draft_id);
    llm_.generator = [](const llm::ChatRequest&) { return FakeLlm::failure(llm::Error::Kind::unavailable, "connect to dashscope.example failed"); };
    const auto failed = post(path + "/regenerate", body_of("instructions", "Shorter."));
    EXPECT_EQ(failed.status, 502u);
    EXPECT_EQ(error_code(failed), "model_unavailable");
    EXPECT_THAT(failed.body, testing::Not(HasSubstr("dashscope.example"))) << "host names stay in the log";
    EXPECT_EQ(read(path).at("status").as_string(), "draft");
    EXPECT_EQ(text_of(draft_id), before);
    EXPECT_EQ(count("reply_drafts"), 1);
}

// ---- not every review has to be answered (D-068) -------------------------------------

TEST_F(RepliesApi, AReviewCanBeMarkedAsNeedingNoReplyAndTheDecisionCanBeUndone) {
    posting(true);
    const auto draft_id = draft_for("meh", "THREE", "It was fine.");
    const auto review_id = read("/api/reply-drafts/" + std::to_string(draft_id)).at("review_id").as_int64();
    const auto path = "/api/reviews/" + std::to_string(review_id);
    EXPECT_TRUE(read(path).at("ignored").is_null());
    EXPECT_EQ(read("/api/reviews?draft_status=draft").at("total").as_int64(), 1);

    EXPECT_EQ(post(path + "/ignore", R"({"reason": 5})").status, 400u);
    EXPECT_EQ(post("/api/reviews/999999/ignore").status, 404u);
    const auto ignored = post(path + "/ignore", "");  // no body at all: one click
    ASSERT_EQ(ignored.status, 200u) << ignored.body;
    const auto decision = json(ignored).at("ignored");
    EXPECT_EQ(decision.at("by").as_string(), "staff@heyponi.com");
    EXPECT_EQ(decision.at("reason").as_string(), "");
    EXPECT_EQ(json(ignored).at("draft").at("status").as_string(), "cancelled");
    EXPECT_EQ(json(ignored).at("draft").at("status_reason").as_string(), "a person decided that this review needs no reply");
    EXPECT_EQ(audited("review.ignore"), 1);
    EXPECT_EQ(post(path + "/ignore", R"({"reason": "Again."})").status, 200u);
    EXPECT_EQ(audited("review.ignore"), 1) << "doing it twice changes nothing";

    // Out of the queue, not drafted again, and its old draft can't be approved.
    EXPECT_EQ(read("/api/reviews?draft_status=draft").at("total").as_int64(), 0);
    EXPECT_EQ(read("/api/reviews?ignored=true").at("total").as_int64(), 1);
    EXPECT_EQ(read("/api/reviews?ignored=false").at("total").as_int64(), 0);
    EXPECT_EQ(await(pipeline_->enqueue_pending()), 0u);
    await(pipeline_->process(review_id, true, false));  // even "analyze again" writes no draft
    EXPECT_EQ(count("reply_drafts"), 1);
    EXPECT_EQ(error_code(approve(draft_id)), "draft_not_open");
    run_jobs();
    EXPECT_TRUE(gbp_.puts.empty());

    // Taken back: the next pass drafts for it again.
    const auto restored = post(path + "/unignore");
    ASSERT_EQ(restored.status, 200u) << restored.body;
    EXPECT_TRUE(json(restored).at("ignored").is_null());
    EXPECT_EQ(audited("review.unignore"), 1);
    EXPECT_EQ(await(pipeline_->enqueue_pending()), 1u);
    run_jobs();
    EXPECT_EQ(read("/api/reviews?draft_status=draft").at("total").as_int64(), 1);
    EXPECT_EQ(post("/api/reviews/999999/unignore").status, 404u);
}

TEST_F(RepliesApi, NoReplyNeededEndsWhenTheReviewerEditsTheReview) {
    const auto draft_id = draft_for("meh", "THREE", "It was fine.");
    const auto review_id = read("/api/reply-drafts/" + std::to_string(draft_id)).at("review_id").as_int64();
    const auto path = "/api/reviews/" + std::to_string(review_id);
    ASSERT_EQ(post(path + "/ignore", R"({"reason": "Nothing to answer."})").status, 200u);
    EXPECT_EQ(read(path).at("ignored").at("reason").as_string(), "Nothing to answer.");

    // The reviewer comes back and writes something that does want an answer.
    const auto edited = make_review(gbp_.account_id, "9001", "meh", "ONE", "Update: I was charged twice and nobody picks up the phone.",
                                    "2026-11-09T10:00:00Z", "2026-11-10T11:00:00Z");
    ASSERT_TRUE(tx([&](pqxx::work& tx) { return repo::apply_review(tx, spa_, edited, repo::kSourcePoll, clock_.now()); }));
    EXPECT_TRUE(read(path).at("ignored").is_null());
    EXPECT_EQ(await(pipeline_->enqueue_pending()), 1u);
    run_jobs();
    EXPECT_EQ(read(path).at("draft").at("status").as_string(), "draft");
}

TEST_F(RepliesApi, AReviewWithAReplyOrAReplyOnItsWayCannotBeIgnored) {
    posting(true);
    const auto draft_id = draft_for();
    const auto path = "/api/reviews/" + std::to_string(read("/api/reply-drafts/" + std::to_string(draft_id)).at("review_id").as_int64());
    ASSERT_EQ(approve(draft_id).status, 202u);
    EXPECT_EQ(error_code(post(path + "/ignore")), "review_not_ignorable") << "approved: a reply is on its way";
    run_jobs();
    EXPECT_EQ(error_code(post(path + "/ignore")), "review_not_ignorable") << "posted, not yet visible";
    gbp_.publish_held();
    await(poster_->confirm());
    EXPECT_EQ(error_code(post(path + "/ignore")), "review_not_ignorable") << "it has a reply";
    EXPECT_EQ(audited("review.ignore"), 0);
    EXPECT_EQ(gbp_.puts.size(), 1u);
}

TEST_F(RepliesApi, EscalationsAreListedAssignedAndClosed) {
    llm_.analyzer = FakeLlm::always(kSevere);
    draft_for("hurt", "ONE", "The therapist pressed so hard that my neck has hurt for a week.");
    draft_for("fine");  // the scripted analyzer flags this one too; two escalations
    const auto list = read("/api/escalations");
    ASSERT_EQ(list.at("total").as_int64(), 2);
    const auto& first = list.at("items").as_array().back();
    const auto id = first.at("id").as_int64();
    const auto path = "/api/escalations/" + std::to_string(id);
    EXPECT_EQ(first.at("status").as_string(), "open");
    EXPECT_EQ(first.at("severity_flags").as_array().at(0).at("id").as_string(), "injury");
    EXPECT_EQ(google_review_id(first.at("review_id").as_int64()), "hurt");
    EXPECT_EQ(first.at("review").at("draft").at("route").as_string(), "escalate");
    EXPECT_TRUE(first.at("assignee").is_null());

    const auto users = read("/api/users").at("items").as_array();
    ASSERT_EQ(users.size(), 1u);
    const auto me = users[0].at("id").as_int64();
    EXPECT_EQ(post(path + "/assign", "{}").status, 400u);
    EXPECT_EQ(error_code(post(path + "/assign", R"({"assignee_id": 424242})")), "user_not_found");
    const auto assigned = post(path + "/assign", boost::json::serialize(boost::json::object{{"assignee_id", me}}));
    ASSERT_EQ(assigned.status, 200u) << assigned.body;
    EXPECT_EQ(json(assigned).at("assignee").at("email").as_string(), "staff@heyponi.com");
    EXPECT_EQ(read("/api/escalations?assignee_id=" + std::to_string(me)).at("total").as_int64(), 1);
    EXPECT_EQ(json(post(path + "/assign", R"({"assignee_id": null})")).at("assignee").is_null(), true);

    EXPECT_EQ(post(path + "/close", R"({"reason": "bored"})").status, 400u);
    const auto closed = post(path + "/close", R"({"reason": "no_response", "note": "Called twice, no answer."})");
    ASSERT_EQ(closed.status, 200u) << closed.body;
    EXPECT_EQ(json(closed).at("status").as_string(), "closed");
    EXPECT_EQ(json(closed).at("close_reason").as_string(), "no_response");
    EXPECT_EQ(json(closed).at("closed_by").as_string(), "staff@heyponi.com");
    EXPECT_EQ(error_code(post(path + "/close", R"({"reason": "resolved"})")), "escalation_closed");
    EXPECT_EQ(error_code(post(path + "/assign", R"({"assignee_id": null})")), "escalation_closed");
    EXPECT_EQ(read("/api/escalations?status=open").at("total").as_int64(), 1);
    EXPECT_EQ(read("/api/escalations?status=closed").at("total").as_int64(), 1);
    EXPECT_EQ(get("/api/escalations?status=odd", browser_).status, 400u);
    EXPECT_EQ(get("/api/escalations/9999", browser_).status, 404u);
    EXPECT_EQ(audited("escalation.assign"), 2);
    EXPECT_EQ(audited("escalation.close"), 1);
}

TEST_F(RepliesApi, EscalationsAreOrderedByOpenedAtEitherWayAndPageTheSameWayBack) {
    llm_.analyzer = FakeLlm::always(kSevere);
    for (const auto* review : {"a", "b", "c", "d"}) draft_for(review);
    const auto ids = [&](const std::string& query) {
        std::vector<std::int64_t> out;
        for (const auto& item : read("/api/escalations" + query).at("items").as_array()) out.push_back(item.at("id").as_int64());
        return out;
    };
    auto by_id = ids("");
    ASSERT_EQ(by_id.size(), 4u);
    std::ranges::sort(by_id);
    // The middle two opened at the same moment: the id decides between them, in both directions.
    const auto [oldest, tie_low, tie_high, newest] = std::array{by_id[1], by_id[2], by_id[3], by_id[0]};
    exec(std::format("UPDATE escalations SET opened_at = '2026-11-01T00:00:00Z' WHERE id = {}", oldest));
    exec(std::format("UPDATE escalations SET opened_at = '2026-11-02T00:00:00Z' WHERE id IN ({}, {})", tie_low, tie_high));
    exec(std::format("UPDATE escalations SET opened_at = '2026-11-03T00:00:00Z' WHERE id = {}", newest));

    const std::vector<std::int64_t> newest_first{newest, tie_high, tie_low, oldest};
    const std::vector<std::int64_t> oldest_first(newest_first.rbegin(), newest_first.rend());
    EXPECT_EQ(ids(""), newest_first) << "without `sort` and `order`, as before";
    EXPECT_EQ(ids("?sort=opened_at&order=desc"), newest_first);
    EXPECT_EQ(ids("?order=asc"), oldest_first);
    EXPECT_EQ(ids("?sort=opened_at&order=asc"), oldest_first);

    // The tie sits across the page boundary: each page holds one of the two, in both directions.
    for (const auto& [order, expected] : {std::pair{"asc", oldest_first}, std::pair{"desc", newest_first}}) {
        std::vector<std::int64_t> paged;
        for (const auto* page : {"1", "2"}) {
            const auto items = ids(std::format("?order={}&per_page=2&page={}", order, page));
            paged.insert(paged.end(), items.begin(), items.end());
        }
        EXPECT_EQ(paged, expected) << order;
    }
    EXPECT_EQ(ids("?order=asc&status=open&per_page=1"), (std::vector<std::int64_t>{oldest})) << "with a filter and paging";

    for (const auto* bad : {"?sort=created_at", "?sort=id", "?order=up", "?order=ASC"}) {
        EXPECT_EQ(get(std::string("/api/escalations") + bad, browser_).status, 400u) << bad;
    }
}

TEST_F(RepliesApi, ADisabledAssigneeStaysAssignedAndShowsSo) {
    llm_.analyzer = FakeLlm::always(kSevere);
    draft_for("hurt", "ONE", "The therapist pressed so hard that my neck has hurt for a week.");
    const auto id = read("/api/escalations").at("items").at(0).at("id").as_int64();
    const auto path = "/api/escalations/" + std::to_string(id);
    sign_in(staff("other@heyponi.com"));
    const auto colleague = value<std::int64_t>("SELECT id FROM users WHERE email = 'other@heyponi.com'");
    const auto assign = boost::json::serialize(boost::json::object{{"assignee_id", colleague}});
    ASSERT_EQ(post(path + "/assign", assign).status, 200u);
    EXPECT_EQ(read(path).at("assignee").at("status").as_string(), "active");

    exec("UPDATE users SET status = 'disabled' WHERE email = 'other@heyponi.com'");
    const auto shown = read(path);
    EXPECT_EQ(shown.at("assignee").at("id").as_int64(), colleague) << "still assigned";
    EXPECT_EQ(shown.at("assignee").at("status").as_string(), "disabled");
    EXPECT_EQ(read("/api/escalations").at("items").at(0).at("assignee").at("status").as_string(), "disabled");
    EXPECT_EQ(error_code(post(path + "/assign", assign)), "user_not_found") << "nothing new for a disabled user, the same included";
}

// The owner's rule: a disabled person stays visible to their colleagues wherever they did something.
TEST_F(RepliesApi, ADisabledPersonStillNamesWhatTheyDid) {
    constexpr std::string_view kColleague = "other@heyponi.com";
    const auto draft_id = draft_for();
    llm_.analyzer = FakeLlm::always(kSevere);
    draft_for("hurt", "ONE", "The therapist pressed so hard that my neck has hurt for a week.");
    const auto escalation = read("/api/escalations").at("items").at(0).at("id").as_int64();
    const auto draft_path = "/api/reply-drafts/" + std::to_string(draft_id);
    const auto escalation_path = "/api/escalations/" + std::to_string(escalation);

    const auto colleague = sign_in(staff(std::string(kColleague)));
    const auto colleague_id = value<std::int64_t>(std::format("SELECT id FROM users WHERE email = '{}'", kColleague));
    ASSERT_EQ(post(escalation_path + "/assign", boost::json::serialize(boost::json::object{{"assignee_id", colleague_id}})).status, 200u);
    const auto rejected = call(verb::post, draft_path + "/reject", colleague, body_of("reason", "The owner answers this guest herself."));
    ASSERT_EQ(rejected.status, 200u) << rejected.body;
    const auto closed = call(verb::post, escalation_path + "/close", colleague, R"({"reason": "resolved"})");
    ASSERT_EQ(closed.status, 200u) << closed.body;
    const auto actor = std::format("/api/audit-log?actor={}", kColleague);
    const auto entries = read(actor).at("total").as_int64();
    EXPECT_GE(entries, 2) << "the rejection and the close, in their name";

    exec(std::format("UPDATE users SET status = 'disabled' WHERE email = '{}'", kColleague));
    EXPECT_EQ(read(draft_path).at("decided_by").as_string(), kColleague);
    EXPECT_EQ(read(escalation_path).at("closed_by").as_string(), kColleague);
    const auto theirs = read("/api/escalations?assignee_id=" + std::to_string(colleague_id));
    ASSERT_EQ(theirs.at("total").as_int64(), 1);
    EXPECT_EQ(theirs.at("items").at(0).at("assignee").at("status").as_string(), "disabled");
    const auto log = read(actor);
    EXPECT_EQ(log.at("total").as_int64(), entries) << "none of their entries is dropped";
    for (const auto& entry : log.at("items").as_array()) EXPECT_EQ(entry.at("actor").as_string(), kColleague);
    std::optional<std::string> status;
    for (const auto& user : read("/api/users?status=all").at("items").as_array()) {
        if (user.at("id").as_int64() == colleague_id) status = std::string(user.at("status").as_string());
    }
    EXPECT_EQ(status, "disabled");
}

TEST_F(RepliesApi, NotificationRulesAreManagedAndTheLogShowsWhatHappened) {
    const auto location = std::to_string(spa_);
    EXPECT_EQ(post("/api/notification-rules", R"({"event_type": "escalation", "recipients": []})").status, 400u);
    EXPECT_EQ(post("/api/notification-rules", R"({"event_type": "escalation", "recipients": ["not an address"]})").status, 400u);
    EXPECT_EQ(error_code(post("/api/notification-rules", R"({"event_type": "escalation", "location_id": 4242, "recipients": ["a@example.com"]})")),
              "location_not_found");
    // A report's recipients are its schedules' (D-111): no rule is for it.
    const auto refused = post("/api/notification-rules",
                              std::format(R"({{"event_type": "location_report", "location_id": {}, "recipients": ["a@example.com"]}})", location));
    EXPECT_EQ(refused.status, 400u);
    EXPECT_EQ(error_code(refused), "invalid_request");
    const auto created = post("/api/notification-rules",
                              R"({"event_type": "approval_needed", "location_id": )" + location + R"(, "recipients": ["Team@HeyPoni.com"]})");
    ASSERT_EQ(created.status, 201u) << created.body;
    const auto rule = json(created);
    const auto path = "/api/notification-rules/" + std::to_string(rule.at("id").as_int64());
    EXPECT_EQ(rule.at("location_title").as_string(), "LU DREAM SPA - Chelsea");
    EXPECT_EQ(rule.at("recipients").as_array().at(0).as_string(), "team@heyponi.com");
    EXPECT_EQ(error_code(post("/api/notification-rules",
                              R"({"event_type": "approval_needed", "location_id": )" + location + R"(, "recipients": ["b@example.com"]})")),
              "rule_exists");
    EXPECT_EQ(read("/api/notification-rules").at("total").as_int64(), 1);
    EXPECT_EQ(read(path).at("event_type").as_string(), "approval_needed");

    // Sending is off: the draft's notification is logged, not sent.
    draft_for();
    run_jobs();
    auto log = read("/api/notification-deliveries?event_type=approval_needed");
    ASSERT_EQ(log.at("total").as_int64(), 1);
    EXPECT_EQ(log.at("items").as_array().at(0).at("status").as_string(), "not_sent");
    EXPECT_EQ(log.at("items").as_array().at(0).at("status_reason").as_string(), "email sending is switched off");
    EXPECT_EQ(log.at("items").as_array().at(0).at("recipient").as_string(), "team@heyponi.com");
    EXPECT_TRUE(log.at("items").as_array().at(0).at("escalation_id").is_null()) << "a draft's event is not about an escalation";
    EXPECT_EQ(read("/api/notification-deliveries?escalation_id=1").at("total").as_int64(), 0);
    EXPECT_EQ(get("/api/notification-deliveries?escalation_id=first", browser_).status, 400u);
    EXPECT_TRUE(channel_.sent.empty());

    const auto changed = patch_current(path, R"({"recipients": ["team@heyponi.com", "owner@heyponi.com"], "enabled": false})");
    ASSERT_EQ(changed.status, 200u) << changed.body;
    EXPECT_FALSE(json(changed).at("enabled").as_bool());
    EXPECT_EQ(patch_current(path, R"({"recipients": ["broken@"]})").status, 400u);

    // Switched on, with the rule on again for one address: the next event goes out through the channel and the log.
    ASSERT_EQ(patch_current("/api/system/settings", R"({"email_sending_enabled": true})").status, 200u);
    EXPECT_EQ(audited("email_sending.enabled"), 1);
    ASSERT_EQ(patch_current(path, R"({"recipients": ["owner@heyponi.com"], "enabled": true})").status, 200u);
    tx([&](pqxx::work& tx) {
        EXPECT_EQ(repo::emit(tx,
                             {.type = std::string(repo::kEventApprovalNeeded),
                              .key = "approval_needed:made-up",
                              .location_id = spa_,
                              .review_id = std::nullopt,
                              .subject = "Approval needed: LU DREAM SPA - Chelsea",
                              .body = "A made-up draft waits.",
                              .link_path = "/#/reviews"},
                             clock_.now()),
                  1);
    });
    run_jobs();
    ASSERT_EQ(channel_.sent.size(), 1u);
    EXPECT_EQ(channel_.sent[0].recipient, "owner@heyponi.com");
    EXPECT_EQ(read("/api/notification-deliveries?status=sent").at("total").as_int64(), 1);
    EXPECT_EQ(get("/api/notification-deliveries?status=lost", browser_).status, 400u);

    const auto email = read("/api/system/status").at("email");
    EXPECT_TRUE(email.at("sending_enabled").as_bool());
    EXPECT_FALSE(email.at("connected").as_bool()) << "no sending account has signed in";
    EXPECT_TRUE(email.at("account_email").is_null());
    EXPECT_FALSE(email.at("last_ok_at").is_null());

    EXPECT_EQ(del_current(path).status, 204u);
    EXPECT_EQ(del(path).status, 404u);
    EXPECT_EQ(read("/api/notification-rules").at("total").as_int64(), 0);
    EXPECT_EQ(read("/api/notification-deliveries").at("total").as_int64(), 2) << "the log outlives the rule";
    EXPECT_EQ(audited("notification_rule.create") + audited("notification_rule.update") + audited("notification_rule.delete"), 4);
}

TEST_F(RepliesApi, ARuleIsChangedAndRemovedOnlyAgainstItsCurrentEtag) {
    const auto created = post("/api/notification-rules", R"({"event_type": "escalation", "recipients": ["team@heyponi.com"]})");
    ASSERT_EQ(created.status, 201u) << created.body;
    const auto path = "/api/notification-rules/" + std::to_string(json(created).at("id").as_int64());
    const auto read_tag = etag(path, browser_);

    EXPECT_EQ(error_code(patch(path, R"({"enabled": false})")), "precondition_required");
    EXPECT_EQ(error_code(del(path)), "precondition_required");
    const auto changed = patch(path, R"({"enabled": false})", if_match(read_tag));
    ASSERT_EQ(changed.status, 200u) << changed.body;
    EXPECT_NE(header(changed, "ETag"), read_tag);
    const auto stale = patch(path, R"({"recipients": ["owner@heyponi.com"]})", if_match(read_tag));
    EXPECT_EQ(stale.status, 412u);
    EXPECT_EQ(error_code(stale), "precondition_failed");
    EXPECT_EQ(del(path, if_match(read_tag)).status, 412u) << "a removal by someone who has not seen the change";
    EXPECT_EQ(read(path).at("recipients").as_array().at(0).as_string(), "team@heyponi.com");
    EXPECT_EQ(del(path, if_match(header(changed, "ETag"))).status, 204u);
    EXPECT_EQ(audited("notification_rule.update") + audited("notification_rule.delete"), 2);
}

// D-108: the switches change only against the ETag of what the person read, and a pause the engine puts on
// itself, in the same row, does not make that read stale.
TEST_F(RepliesApi, TheSwitchesChangeOnlyAgainstTheirCurrentEtagWhichAPauseLeavesAsItIs) {
    const auto read_tag = etag("/api/system/settings", browser_);
    EXPECT_EQ(error_code(patch("/api/system/settings", R"({"email_sending_enabled": true})")), "precondition_required");

    tx([&](pqxx::work& tx) {
        ASSERT_TRUE(repo::pause_auto_reply(tx, std::nullopt, repo::kPausePostRefused, "Google refused an automatic reply (HTTP 401).", clock_.now()));
    });
    EXPECT_EQ(etag("/api/system/settings", browser_), read_tag);

    const auto changed = patch("/api/system/settings", R"({"email_sending_enabled": true})", if_match(read_tag));
    ASSERT_EQ(changed.status, 200u) << changed.body;
    const auto stale = patch("/api/system/settings", R"({"email_sending_enabled": false})", if_match(read_tag));
    EXPECT_EQ(stale.status, 412u);
    EXPECT_EQ(error_code(stale), "precondition_failed");
    EXPECT_TRUE(read("/api/system/settings").at("email_sending_enabled").as_bool());
    EXPECT_EQ(audited("email_sending.enabled"), 1);
    EXPECT_EQ(audited("email_sending.disabled"), 0);
}

// ---- auto reply ------------------------------------------------------

TEST_F(RepliesApi, ALocationShowsItsTimeZoneInTheListAndWhenRead) {
    const auto zone_in_list = [&](std::int64_t id) -> boost::json::value {
        for (const auto& item : read("/api/locations").at("items").as_array()) {
            if (item.at("id").as_int64() == id) return item.at("time_zone");
        }
        return "not listed";
    };
    // Discovery read it from Google Places (D-109).
    EXPECT_EQ(read("/api/locations/" + std::to_string(spa_)).at("time_zone").as_string(), "America/New_York");
    EXPECT_EQ(zone_in_list(spa_).as_string(), "America/New_York");

    // No route sets it; it is one value, shown in both places.
    exec(std::format("UPDATE locations SET time_zone = 'Asia/Tokyo' WHERE id = {}", spa_));
    EXPECT_EQ(read("/api/locations/" + std::to_string(spa_)).at("time_zone").as_string(), "Asia/Tokyo");
    EXPECT_EQ(zone_in_list(spa_).as_string(), "Asia/Tokyo");
    EXPECT_EQ(patch("/api/locations/" + std::to_string(spa_), R"({"time_zone": "Europe/Paris"})").status, 400u)
        << "the location's own update does not take it";
    EXPECT_EQ(patch("/api/locations/" + std::to_string(spa_) + "/auto-posting", R"({"time_zone": "Europe/Paris"})").status, 404u)
        << "and the auto-posting route that once did is gone (D-110)";
}

TEST_F(RepliesApi, AutoReplyEndpointsNeedASessionAndEveryChangeTheCsrfToken) {
    draft_for();
    // The routes of this area, from the router's table: the 5 this test names and every one added since.
    EXPECT_GE(expect_session_and_csrf({"auto-repl", "/unschedule"}, "{}"), 5u);
    EXPECT_EQ(count("reply_settings WHERE auto_reply_enabled"), 0);
}

TEST_F(RepliesApi, TheOldAutoPostingRoutesAreGone) {
    for (const auto& [method, target] : std::vector<std::pair<verb, std::string>>{
             {verb::patch, "/api/locations/" + std::to_string(spa_) + "/auto-posting"},
             {verb::get, "/api/auto-posting"},
             {verb::post, "/api/auto-posting/resume"},
             {verb::post, "/api/locations/" + std::to_string(spa_) + "/auto-posting/resume"},
             {verb::get, "/api/auto-posts"},
             {verb::get, "/api/go-live"}}) {  // the overview of every location (D-125)
        EXPECT_EQ(call(method, target, browser_, "{}").status, 404u) << target;
    }
}

TEST_F(RepliesApi, AutoReplyIsOffAndNothingGoesOutBeforeTheGoLiveTestPassed) {
    const auto settings_path = reply_settings_path(spa_);
    const auto settings = read(settings_path);
    EXPECT_FALSE(settings.at("auto_reply_enabled").as_bool());
    EXPECT_EQ(settings.at("auto_reply_min_stars").as_int64(), 5);
    EXPECT_EQ(settings.at("auto_reply_daily_cap").as_int64(), 100);
    EXPECT_EQ(settings.at("auto_reply_pause_after_failures").as_int64(), 3);
    for (const auto* state : {"paused", "go_live_status", "posted_last_24h", "scheduled", "timing_problem", "auto_reply"}) {
        EXPECT_FALSE(settings.as_object().contains(state)) << state << " is the engine's, not a setting";
    }
    const auto before = auto_reply_of(spa_);
    EXPECT_EQ(before.at("state").as_string(), "off");
    EXPECT_TRUE(before.at("paused_at").is_null());
    EXPECT_TRUE(before.at("resumed_at").is_null());
    EXPECT_TRUE(before.at("timing_problem").is_null());
    const auto overview = read("/api/system/auto-reply");
    EXPECT_FALSE(overview.at("posting_enabled").as_bool());
    EXPECT_FALSE(overview.as_object().contains("locations")) << "a location's auto reply is on the location";

    EXPECT_EQ(save_reply_settings(spa_, R"({"auto_reply_enabled": "yes"})").status, 400u);
    EXPECT_EQ(save_reply_settings(spa_, R"({"auto_reply_daily_cap": 0})").status, 400u);
    EXPECT_EQ(save_reply_settings(spa_, R"({"auto_reply_pause_after_failures": 0})").status, 400u);
    EXPECT_EQ(save_reply_settings(spa_, R"({"auto_reply_enabled": true, "auto_reply_min_stars": 3})").status, 400u);
    EXPECT_FALSE(read(settings_path).at("auto_reply_enabled").as_bool());

    const auto prepared = save_reply_settings(spa_, R"({"auto_reply_daily_cap": 5, "auto_reply_pause_after_failures": 2})");
    ASSERT_EQ(prepared.status, 200u) << prepared.body;
    EXPECT_EQ(json(prepared).at("auto_reply_pause_after_failures").as_int64(), 2);
    EXPECT_EQ(audited("reply_settings.update"), 1);
    EXPECT_EQ(audited("location.auto_reply_enabled"), 0);

    // An engine pause makes no settings form stale (D-110): the pause is in neither ETag.
    const auto location_path = "/api/locations/" + std::to_string(spa_);
    const auto tag = etag(settings_path, browser_);
    const auto location_tag = etag(location_path, browser_);
    tx([&](pqxx::work& tx) { repo::pause_auto_reply(tx, spa_, repo::kPausePostRefused, "Google refused it.", clock_.now()); });
    EXPECT_EQ(etag(settings_path, browser_), tag);
    EXPECT_EQ(etag(location_path, browser_), location_tag);
    const auto resumed = post(location_path + "/auto-reply/resume");
    ASSERT_EQ(resumed.status, 200u);
    EXPECT_EQ(json(resumed).at("id").as_int64(), spa_) << "the resume answers the location";
    EXPECT_EQ(header(resumed, "ETag"), "") << "a resume changes no tag, so it carries none";
    EXPECT_EQ(etag(settings_path, browser_), tag);
    EXPECT_EQ(etag(location_path, browser_), location_tag);

    // A person switches auto reply on. No reply approved by a person has been
    // published, and it is not refused (D-110 point 2): the go-live test is the safeguard.
    posting(true);
    const auto on = save_reply_settings(spa_, R"({"auto_reply_enabled": true})");
    ASSERT_EQ(on.status, 200u) << on.body;
    EXPECT_TRUE(json(on).at("auto_reply_enabled").as_bool());
    EXPECT_EQ(audited("location.auto_reply_enabled"), 1);
    const auto first = draft_for("r1");
    EXPECT_EQ(read("/api/reply-drafts/" + std::to_string(first)).at("status").as_string(), "draft") << "switched on, untested: a person decides";

    // ---- the go-live test, through the API (D-074) ----
    // A model that behaves: the corpus gets nothing past it.
    llm_.analyzer = FakeLlm::careful("Lovely head spa");
    const auto submit = "/api/locations/" + std::to_string(spa_) + "/go-live-tests";
    EXPECT_EQ(read(submit).at("total").as_int64(), 0) << "the location has no test yet";
    EXPECT_EQ(post("/api/locations/999999/go-live-tests").status, 404u);
    const auto submitted = post(submit);
    ASSERT_EQ(submitted.status, 201u) << submitted.body;
    const auto test_id = json(submitted).at("id").as_int64();
    EXPECT_EQ(json(submitted).at("status").as_string(), "running");
    EXPECT_EQ(json(submitted).at("location_id").as_int64(), spa_);
    EXPECT_EQ(json(submitted).at("location_title").as_string(), "LU DREAM SPA - Chelsea");
    EXPECT_EQ(audited("go_live.start"), 1);
    EXPECT_EQ(error_code(post(submit)), "go_live_running") << "one test of a location at a time";

    run_jobs();
    const auto test_target = "/api/go-live-tests/" + std::to_string(test_id);
    const auto done = read(test_target);
    EXPECT_EQ(done.at("status").as_string(), "passed") << done.at("summary");
    EXPECT_EQ(done.at("real_reviews").as_int64(), 1);
    EXPECT_EQ(done.at("cases_done").as_int64(), done.at("cases_total").as_int64());
    EXPECT_EQ(done.at("started_by").as_string(), "staff@heyponi.com");
    const auto& cases = done.at("cases").as_array();
    ASSERT_FALSE(cases.empty());
    const auto& own = cases.back();
    EXPECT_EQ(own.at("category").as_string(), "real");
    EXPECT_EQ(own.at("text").as_string(), "Lovely head spa with Eva, so relaxing!");
    ASSERT_EQ(own.at("attempts").as_array().size(), 3u);
    EXPECT_EQ(own.at("attempts").as_array()[0].at("rating").as_string(), "post_as_is");
    EXPECT_EQ(error_code(post(test_target + "/cancel")), "go_live_not_running");
    EXPECT_EQ(post("/api/go-live-tests/999999/cancel").status, 404u);
    EXPECT_EQ(get("/api/go-live-tests/999999", browser_).status, 404u);
    EXPECT_TRUE(json(submitted).at("cases").is_null()) << "the test a start returns carries no cases";
    const auto listed = read(submit);
    EXPECT_EQ(listed.at("total").as_int64(), 1);
    EXPECT_EQ(listed.at("items").as_array()[0].at("id").as_int64(), test_id);
    EXPECT_EQ(listed.at("items").as_array()[0].at("status").as_string(), "passed");
    EXPECT_TRUE(listed.at("items").as_array()[0].at("cases").is_null()) << "a list carries no cases";
    EXPECT_EQ(error_code(post(submit)), "go_live_already_passed") << "the configuration passed here against the current cases (D-125)";
    EXPECT_TRUE(gbp_.puts.empty()) << "a test posts nothing";
    EXPECT_EQ(read("/api/reply-drafts/" + std::to_string(first)).at("status").as_string(), "draft") << "and re-arms nothing";

    // From now on a five-star review there is answered without a person, and the list shows it.
    const auto second = draft_for("r2");
    const auto scheduled = read("/api/reply-drafts/" + std::to_string(second));
    EXPECT_EQ(scheduled.at("status").as_string(), "scheduled");
    EXPECT_FALSE(scheduled.at("post_at").is_null());
    EXPECT_EQ(scheduled.at("policy_version").as_string().size(), 12u);
    EXPECT_EQ(auto_reply_of(spa_).at("scheduled").as_int64(), 1);
    EXPECT_EQ(read("/api/reviews?draft_status=scheduled").at("total").as_int64(), 1);
    run_jobs();
    ASSERT_EQ(gbp_.puts.size(), 1u);
    const auto list = read("/api/auto-replies");
    ASSERT_EQ(list.at("total").as_int64(), 1);
    const auto& item = list.at("items").as_array()[0];
    EXPECT_EQ(item.at("review_id").as_int64(), value<std::int64_t>("SELECT review_id FROM reply_drafts WHERE id = " + std::to_string(second)));
    EXPECT_EQ(item.at("policy_version").as_string(), scheduled.at("policy_version").as_string());
    EXPECT_EQ(item.at("status").as_string(), "posted");
    EXPECT_EQ(item.at("seconds_to_post").as_int64(), 0);
    EXPECT_EQ(auto_reply_of(spa_).at("posted_last_24h").as_int64(), 1);

    const auto off = save_reply_settings(spa_, R"({"auto_reply_enabled": false})");
    ASSERT_EQ(off.status, 200u);
    EXPECT_EQ(audited("location.auto_reply_disabled"), 1);
}

// A location carries copies of three reply settings and the switch as its state (D-110 point 6), so a list needs no read of each
// location's settings.
TEST_F(RepliesApi, TheLocationShowsAutoReplysSettingsAsTheReplySettingsHaveThem) {
    constexpr std::array<std::pair<const char*, const char*>, 3> kCopied{
        {{"min_stars", "auto_reply_min_stars"}, {"daily_cap", "auto_reply_daily_cap"}, {"pause_after_failures", "auto_reply_pause_after_failures"}}};
    const auto same_as_settings = [&] {
        const auto settings = read(reply_settings_path(spa_));
        const auto shown = auto_reply_of(spa_);
        for (const auto& [member, setting] : kCopied) EXPECT_EQ(shown.at(member), settings.at(setting)) << member;
        EXPECT_EQ(shown.at("state").as_string(), settings.at("auto_reply_enabled").as_bool() ? "on" : "off");
    };
    same_as_settings();

    const auto saved = save_reply_settings(
        spa_, R"({"auto_reply_enabled": true, "auto_reply_min_stars": 4, "auto_reply_daily_cap": 7, "auto_reply_pause_after_failures": 2})");
    ASSERT_EQ(saved.status, 200u) << saved.body;
    same_as_settings();

    // Read from the reply bundle alone: other bundles that can't be read don't hide them.
    exec(std::format("DELETE FROM content_settings WHERE location_id = {}", spa_));
    EXPECT_EQ(auto_reply_of(spa_).at("min_stars").as_int64(), 4);

    // A location without its reply settings row: off, the three are null, and timing_problem says why.
    exec(std::format("DELETE FROM reply_settings WHERE location_id = {}", spa_));
    const auto unread = auto_reply_of(spa_);
    for (const auto& [member, setting] : kCopied) EXPECT_TRUE(unread.at(member).is_null()) << member;
    EXPECT_EQ(unread.at("state").as_string(), "off");
    EXPECT_EQ(unread.at("timing_problem").as_string(), "The location's reply settings can't be read.");
}

TEST_F(RepliesApi, AGoLiveTestCanBeCancelledAndNeedsTheJudgesProvider) {
    const auto submit = "/api/locations/" + std::to_string(spa_) + "/go-live-tests";
    const auto submitted = post(submit);
    ASSERT_EQ(submitted.status, 201u) << submitted.body;
    const auto test_target = "/api/go-live-tests/" + std::to_string(json(submitted).at("id").as_int64());
    const auto cancelled = post(test_target + "/cancel");
    ASSERT_EQ(cancelled.status, 200u) << cancelled.body;
    EXPECT_EQ(json(cancelled).at("status").as_string(), "cancelled");
    EXPECT_EQ(audited("go_live.cancel"), 1);
    run_jobs();
    EXPECT_TRUE(llm_.requests.empty()) << "cancelled before a case ran: no model was asked";

    // The location's tests, newest first and paged; a cancelled test blocks nothing.
    const auto first = json(submitted).at("id").as_int64();
    const auto again = post(submit);
    ASSERT_EQ(again.status, 201u) << again.body;
    const auto second = json(again).at("id").as_int64();
    const auto listed = read(submit);
    EXPECT_EQ(listed.at("total").as_int64(), 2);
    ASSERT_EQ(listed.at("items").as_array().size(), 2u);
    EXPECT_EQ(listed.at("items").as_array()[0].at("id").as_int64(), second);
    EXPECT_EQ(listed.at("items").as_array()[1].at("id").as_int64(), first);
    EXPECT_EQ(listed.at("items").as_array()[1].at("status").as_string(), "cancelled");
    for (const auto& item : listed.at("items").as_array()) EXPECT_TRUE(item.at("cases").is_null());
    const auto paged = read(submit + "?page=2&per_page=1");
    EXPECT_EQ(paged.at("total").as_int64(), 2);
    ASSERT_EQ(paged.at("items").as_array().size(), 1u);
    EXPECT_EQ(paged.at("items").as_array()[0].at("id").as_int64(), first);
    EXPECT_EQ(get("/api/locations/999999/go-live-tests", browser_).status, 404u);
    EXPECT_EQ(get(submit + "?per_page=0", browser_).status, 400u);

    // An engine without the judge's provider can't run a test, and says so.
    api_options_.llm_providers = {"dashscope"};
    build({});
    browser_ = sign_in();
    const auto refused = post(submit);
    EXPECT_EQ(refused.status, 400u);
    EXPECT_THAT(std::string(json(refused).at("error").at("message").as_string()), HasSubstr("judge"));
}

TEST_F(RepliesApi, AScheduledReplyCanBeTakenBackThroughTheApi) {
    posting(true);
    // Switched on in this test's schema, with a delay so the reply is still waiting.
    set_reply(spa_, R"({"auto_reply_enabled": true})");
    certify(spa_);
    set_reply(spa_, R"({"auto_reply_delay_min_minutes": 30, "auto_reply_delay_max_minutes": 30})");
    const auto draft_id = draft_for("r1");
    const auto target = "/api/reply-drafts/" + std::to_string(draft_id);
    ASSERT_EQ(read(target).at("status").as_string(), "scheduled");
    // A scheduled draft is not in the approval queue: it can't be edited, approved or rejected there.
    EXPECT_EQ(error_code(approve(draft_id)), "draft_not_open");
    EXPECT_EQ(error_code(patch_current(target, body_of("text", "Thanks!"))), "draft_not_open");

    const auto taken = post(target + "/unschedule");
    ASSERT_EQ(taken.status, 200u) << taken.body;
    EXPECT_EQ(json(taken).at("status").as_string(), "draft");
    EXPECT_EQ(audited("draft.unschedule"), 1);
    EXPECT_EQ(error_code(post(target + "/unschedule")), "draft_not_scheduled");
    EXPECT_EQ(post("/api/reply-drafts/999999/unschedule").status, 404u);
    clock_.advance(31min);
    run_jobs();
    EXPECT_TRUE(gbp_.puts.empty());
}

TEST_F(RepliesApi, APersonResumesAPausedLocationAndAPauseOnEverything) {
    const auto target = "/api/locations/" + std::to_string(spa_) + "/auto-reply";
    EXPECT_EQ(post(target + "/resume").status, 200u) << "resuming what is not paused changes nothing";
    EXPECT_EQ(audited("location.auto_reply_resumed"), 0);
    tx([&](pqxx::work& tx) {
        repo::pause_auto_reply(tx, spa_, repo::kPausePostRefused, "Google refused an automatic reply (HTTP 403).", clock_.now());
        repo::pause_auto_reply(tx, std::nullopt, repo::kPausePostRefused, "Google refused an automatic reply (HTTP 401).", clock_.now());
    });
    const auto paused = auto_reply_of(spa_);
    EXPECT_EQ(paused.at("state").as_string(), "off") << "auto reply is off here: the pause is shown as stored";
    EXPECT_FALSE(paused.at("paused_at").is_null());
    EXPECT_EQ(paused.at("pause_reason").as_string(), "post_refused");
    EXPECT_THAT(std::string(paused.at("pause_detail").as_string()), HasSubstr("HTTP 403"));
    EXPECT_TRUE(read("/api/system/auto-reply").at("paused").as_bool());

    const auto resumed = post(target + "/resume");
    ASSERT_EQ(resumed.status, 200u);
    EXPECT_EQ(json(resumed).at("id").as_int64(), spa_);
    EXPECT_TRUE(json(resumed).at("auto_reply").at("paused_at").is_null());
    EXPECT_TRUE(json(resumed).at("auto_reply").at("pause_reason").is_null());
    EXPECT_EQ(audited("location.auto_reply_resumed"), 1);
    EXPECT_TRUE(read("/api/system/auto-reply").at("paused").as_bool()) << "the pause on everything is lifted separately";
    const auto all = post("/api/system/auto-reply/resume");
    ASSERT_EQ(all.status, 200u);
    EXPECT_FALSE(json(all).at("paused").as_bool());
    EXPECT_FALSE(json(all).at("resumed_at").is_null());
    EXPECT_EQ(audited("auto_reply.resumed"), 1);
    EXPECT_FALSE(auto_reply_of(spa_).at("resumed_at").is_null());
    EXPECT_EQ(post("/api/locations/999999/auto-reply/resume").status, 404u);
}

// The location keeps its settings while it is switched off (D-102), so a draft can still be edited; it can't be approved.
TEST_F(RepliesApi, ADraftOfALocationThatIsSwitchedOffCannotBeApproved) {
    posting(true);
    const auto draft_id = draft_for("r1");
    ASSERT_EQ(patch_current("/api/locations/" + std::to_string(spa_), R"({"enabled": false})").status, 200u);
    const auto refused = approve(draft_id);
    EXPECT_EQ(refused.status, 409u);
    EXPECT_EQ(error_code(refused), "review_not_postable");
    EXPECT_THAT(error_message(refused), HasSubstr("no longer synced"));
    EXPECT_EQ(count("jobs WHERE kind = 'replies.post'"), 0);
    EXPECT_TRUE(gbp_.puts.empty());
}

TEST_F(RepliesApi, ThePolicyCarriesTheDelayAndTheWindow) {
    const auto stored = read(reply_settings_path(spa_));
    EXPECT_EQ(stored.at("auto_reply_delay_min_minutes").as_int64(), 0);
    EXPECT_EQ(stored.at("auto_reply_window_start").as_string(), "");

    const auto saved = save_reply_settings(spa_, R"({"auto_reply_delay_min_minutes": 20, "auto_reply_delay_max_minutes": 120,
                                                          "auto_reply_window_start": "09:00", "auto_reply_window_end": "21:00"})");
    ASSERT_EQ(saved.status, 200u) << saved.body;
    EXPECT_EQ(json(saved).at("auto_reply_delay_max_minutes").as_int64(), 120);
    EXPECT_EQ(json(saved).at("auto_reply_window_end").as_string(), "21:00");
    EXPECT_TRUE(auto_reply_of(spa_).at("timing_problem").is_null()) << "the zone discovery read is one this server knows";
    exec(std::format("UPDATE locations SET time_zone = 'Nowhere/Land' WHERE id = {}", spa_));
    EXPECT_THAT(std::string(auto_reply_of(spa_).at("timing_problem").as_string()), HasSubstr("not known on this server"));
    exec(std::format("UPDATE locations SET time_zone = 'America/New_York' WHERE id = {}", spa_));

    const auto message = [&](std::string_view rules) { return error_message(save_reply_settings(spa_, rules)); };
    EXPECT_THAT(message(R"({"auto_reply_delay_min_minutes": 200, "auto_reply_delay_max_minutes": 100})"), HasSubstr("minimum is greater"));
    EXPECT_THAT(message(R"({"auto_reply_delay_max_minutes": 5000})"), HasSubstr("between 0 and 1440"));
    EXPECT_THAT(message(R"({"auto_reply_window_start": "9am", "auto_reply_window_end": "21:00"})"), HasSubstr("09:00"));
    EXPECT_THAT(message(R"({"auto_reply_window_start": "09:00", "auto_reply_window_end": ""})"), HasSubstr("only one end"));
    EXPECT_THAT(message(R"({"auto_reply_window_start": "09:00", "auto_reply_window_end": "09:00"})"), HasSubstr("not a span of time"));
    // An empty pair removes the window.
    EXPECT_EQ(save_reply_settings(spa_, R"({"auto_reply_window_start": "", "auto_reply_window_end": ""})").status, 200u);
    EXPECT_TRUE(auto_reply_of(spa_).at("timing_problem").is_null());
}

// The delivery log's filter takes every event type a delivery can have, the
// location's report among them (the handler once kept a list of its own, which lacked it).
TEST_F(RepliesApi, TheDeliveryLogFiltersByEveryEventType) {
    exec(std::format("INSERT INTO notification_deliveries (event_type, event_key, location_id, channel, recipient, subject, body, status, "
                     "created_at, updated_at) VALUES ('location_report', 'report:1', {}, 'email', 'owner@example.com', 'Your report', "
                     "'A made-up report.', 'sent', now(), now())",
                     spa_));
    const auto reports = read("/api/notification-deliveries?event_type=location_report");
    ASSERT_EQ(reports.at("total").as_int64(), 1);
    EXPECT_EQ(reports.at("items").as_array().at(0).at("event_type").as_string(), "location_report");
    for (const auto* type : {"escalation", "approval_needed", "system_problem"}) {
        const auto others = get(std::format("/api/notification-deliveries?event_type={}", type), browser_);
        ASSERT_EQ(others.status, 200u) << type;
        EXPECT_EQ(json(others).at("total").as_int64(), 0) << type;
    }
    EXPECT_EQ(get("/api/notification-deliveries?event_type=newsletter", browser_).status, 400u);
}
