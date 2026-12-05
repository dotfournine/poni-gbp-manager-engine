// The engine's entities as the API returns them. Each struct must match the
// schema of the same name in api/openapi.yaml: Boost.Describe turns it into
// JSON as is. Timestamps are RFC 3339 strings in UTC; a std::optional that is
// empty becomes JSON null.
#pragma once

#include "domain/industry.hpp"
#include "domain/local_post.hpp"
#include "domain/paged.hpp"
#include "domain/post_help.hpp"
#include "domain/reply_checks.hpp"
#include "domain/review_pipeline.hpp"

#include <boost/describe/class.hpp>
#include <boost/json/value.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace poni::model {

struct User {
    std::int64_t id = 0;
    std::string email;
    std::string name;
    std::optional<std::string> picture_url;
    // Read from the row for a list; a session's user takes the default, since only an active user has a session.
    std::string status = "active";
    // "admin" or "staff" (D-127), always read from the row: no default that could pass for one.
    std::string role;
};
BOOST_DESCRIBE_STRUCT(User, (), (id, email, name, picture_url, status, role))

struct SignInMethods {
    bool google = false;
    bool dev = false;
    std::string domain;
};
BOOST_DESCRIBE_STRUCT(SignInMethods, (), (google, dev, domain))

struct Session {
    bool authenticated = false;
    std::optional<User> user;
    std::optional<std::string> csrf_token;
    SignInMethods sign_in;
    bool google_mock = false;
};
BOOST_DESCRIBE_STRUCT(Session, (), (authenticated, user, csrf_token, sign_in, google_mock))

// What the phone app gets for signing in (D-095): its bearer token, given this once.
struct AppToken {
    std::string token;
    std::string expires_at;
    Session session;
};
BOOST_DESCRIBE_STRUCT(AppToken, (), (token, expires_at, session))

struct Client {
    std::int64_t id = 0;
    std::string name;
    std::string contact_name;  // the person at the client whose address is `email`
    std::string email;
    std::vector<std::string> additional_emails;  // in the order given, without `email`
    // The staff member who looks after the client (D-102 point 12): the Workspace directory's address and name for them.
    std::string account_manager_email;
    std::string account_manager_name;
    std::string notes;
    // A group of locations for bookkeeping only (D-102): archiving changes nothing about them.
    bool archived = false;
    std::int64_t location_count = 0;
    std::vector<std::int64_t> location_ids;
    std::string created_at;
    std::string updated_at;
};
BOOST_DESCRIBE_STRUCT(Client, (), (id, name, contact_name, email, additional_emails, account_manager_email, account_manager_name, notes, archived, location_count, location_ids, created_at, updated_at))

using ClientList = Paged<Client>;

// Auto reply at one location as the engine keeps it (D-110).
struct LocationAutoReply {
    std::string state = "off";
    std::optional<std::string> pause_reason;
    std::optional<std::string> pause_detail;
    std::optional<std::string> paused_at;
    std::optional<std::string> resumed_at;
    std::int64_t posted_last_24h = 0;
    std::int64_t scheduled = 0;
    std::optional<std::string> timing_problem;
    std::optional<std::int64_t> min_stars;
    std::optional<std::int64_t> daily_cap;
    std::optional<std::int64_t> pause_after_failures;
};
BOOST_DESCRIBE_STRUCT(LocationAutoReply, (),
                      (state, pause_reason, pause_detail, paused_at, resumed_at, posted_last_24h, scheduled, timing_problem, min_stars,
                       daily_cap, pause_after_failures))

struct Location {
    std::int64_t id = 0;
    std::string google_location_id;
    std::string google_account_id;
    std::optional<std::int64_t> client_id;
    std::optional<std::string> client_name;
    bool enabled = false;
    std::optional<std::string> industry_key;
    std::optional<std::string> analyze_from;
    std::string title;
    std::optional<std::string> store_code;
    std::optional<std::string> primary_category;
    std::optional<std::string> address;
    std::optional<std::string> locality;
    std::optional<std::string> administrative_area;
    std::optional<std::string> postal_code;
    std::optional<std::string> region_code;
    std::optional<std::string> phone;
    std::optional<std::string> website_uri;
    std::optional<std::string> maps_uri;
    std::string access_status;  // "active" or "lost"
    std::optional<std::string> access_lost_at;
    std::string first_seen_at;
    std::string last_seen_at;
    bool posting_enabled = true;
    std::int64_t review_count = 0;
    std::int64_t unreplied_count = 0;
    std::optional<double> average_rating;
    std::optional<std::string> reviews_polled_at;
    std::optional<std::string> reviews_full_synced_at;
    std::optional<std::string> last_sync_error;
    std::optional<std::string> last_sync_error_at;
    std::optional<std::string> local_posts_synced_at;
    std::optional<std::string> local_posts_sync_error;
    std::optional<std::string> local_posts_sync_error_at;
    std::string time_zone;
    LocationAutoReply auto_reply;
    std::string go_live_status;
};
BOOST_DESCRIBE_STRUCT(Location, (),
                      (id, google_location_id, google_account_id, client_id, client_name, enabled, industry_key, analyze_from,
                       title, store_code, primary_category,
                       address, locality, administrative_area, postal_code, region_code, phone, website_uri, maps_uri,
                       access_status, access_lost_at, first_seen_at, last_seen_at,
                       posting_enabled, review_count,
                       unreplied_count, average_rating, reviews_polled_at, reviews_full_synced_at, last_sync_error,
                       last_sync_error_at, local_posts_synced_at, local_posts_sync_error, local_posts_sync_error_at,
                       time_zone, auto_reply, go_live_status))

using LocationList = Paged<Location>;

// A person's decision that a review needs no reply (D-068).
struct ReviewIgnore {
    std::string by;  // email
    std::string at;
    std::string reason;  // may be empty
};
BOOST_DESCRIBE_STRUCT(ReviewIgnore, (), (by, at, reason))

struct ReviewReply {
    std::string text;
    std::optional<std::string> google_updated_at;
    std::optional<std::string> state;
    std::optional<std::string> origin;  // "external" or "system"
};
BOOST_DESCRIBE_STRUCT(ReviewReply, (), (text, google_updated_at, state, origin))

// What the analyzer found in one version of a review.
struct ReviewAnalysis {
    std::int64_t id = 0;
    std::string status;  // "ok" or "failed"
    std::optional<std::string> error;
    std::string language;
    std::string script;
    std::string sentiment;
    bool contains_complaint = false;
    std::vector<domain::TopicMention> topics;
    std::vector<domain::ItemMention> items;
    std::vector<domain::RaisedFlag> severity_flags;
    bool manipulation_suspected = false;
    std::string manipulation_evidence;
    std::string summary_en;
    std::string industry_key;
    std::optional<std::string> model;
    std::string prompt_version;
    bool is_current = false;
    std::string created_at;
};
BOOST_DESCRIBE_STRUCT(ReviewAnalysis, (),
                      (id, status, error, language, script, sentiment, contains_complaint, topics, items, severity_flags,
                       manipulation_suspected, manipulation_evidence, summary_en, industry_key, model,
                       prompt_version, is_current, created_at))

// One attempt of the engine to put a reply on Google.
struct ReplyPost {
    std::int64_t id = 0;
    std::string status;  // "posting", "posted", "published", "failed", "unconfirmed" or "superseded"
    std::string started_at;
    std::optional<std::string> posted_at;
    std::optional<std::string> published_at;
    std::optional<std::string> error;
};
BOOST_DESCRIBE_STRUCT(ReplyPost, (), (id, status, started_at, posted_at, published_at, error))

struct ReplyDraft {
    std::int64_t id = 0;
    std::int64_t review_id = 0;
    std::string status;
    std::optional<std::string> status_reason;
    std::string route;  // "auto_reply", "approval_queue" or "escalate"
    std::vector<std::string> route_reasons;
    std::string mode;
    std::string text;
    std::string language;
    std::optional<std::string> script;
    bool generator_manipulation_suspected = false;
    std::vector<domain::CheckResult> checks;
    std::string model;
    std::string prompt_version;
    boost::json::value inputs;
    std::string generated_text;
    std::optional<std::string> instructions;
    std::optional<std::string> created_by;
    std::optional<std::string> edited_by;
    std::optional<std::string> edited_at;
    std::optional<std::string> decided_by;
    std::optional<std::string> decided_at;
    std::optional<ReplyPost> post;
    std::optional<std::string> post_at;
    std::optional<std::string> policy_version;
    std::string created_at;
    std::string updated_at;
};
BOOST_DESCRIBE_STRUCT(ReplyDraft, (),
                      (id, review_id, status, status_reason, route, route_reasons, mode, text,
                       language, script, generator_manipulation_suspected,
                       checks, model, prompt_version, inputs, generated_text, instructions, created_by, edited_by,
                       edited_at, decided_by, decided_at, post, post_at, policy_version, created_at, updated_at))

struct ReplyDraftList {
    std::vector<ReplyDraft> items;
};
BOOST_DESCRIBE_STRUCT(ReplyDraftList, (), (items))

struct Review {
    std::int64_t id = 0;
    std::int64_t location_id = 0;
    std::string location_title;
    std::optional<std::int64_t> client_id;
    std::optional<std::string> client_name;
    std::optional<std::int64_t> rating;
    std::optional<std::string> comment;
    std::optional<std::string> original_text;
    std::optional<std::string> translated_text;
    std::optional<std::string> language;
    std::optional<std::string> reviewer_name;
    std::optional<std::string> reviewer_photo_url;
    bool reviewer_anonymous = false;
    std::string google_created_at;
    std::string google_updated_at;
    bool has_reply = false;
    std::optional<ReviewReply> reply;
    std::string status;  // "active" or "removed"
    std::optional<std::string> removed_at;
    std::string first_seen_at;
    std::string last_seen_at;
    std::optional<ReviewIgnore> ignored;
    std::optional<ReviewAnalysis> analysis;
    std::optional<ReplyDraft> draft;
};
BOOST_DESCRIBE_STRUCT(Review, (),
                      (id, location_id, location_title, client_id, client_name, rating, comment,
                       original_text, translated_text, language, reviewer_name, reviewer_photo_url, reviewer_anonymous,
                       google_created_at, google_updated_at, has_reply, reply, status, removed_at, first_seen_at, last_seen_at,
                       ignored, analysis, draft))

using ReviewList = Paged<Review>;

struct ReviewEvent {
    std::int64_t id = 0;
    std::string kind;
    std::string source;
    std::string occurred_at;
    boost::json::value detail;
};
BOOST_DESCRIBE_STRUCT(ReviewEvent, (), (id, kind, source, occurred_at, detail))

struct ReviewEventList {
    std::vector<ReviewEvent> items;
};
BOOST_DESCRIBE_STRUCT(ReviewEventList, (), (items))

struct AuditEntry {
    std::int64_t id = 0;
    std::string occurred_at;
    std::string actor_type;
    std::string actor;
    std::string action;
    std::string object_type;
    std::string object_id;
    std::optional<std::int64_t> location_id;  // D-103
    std::optional<std::string> location_title;
    boost::json::value before;
    boost::json::value after;
    std::optional<std::string> ip;
};
BOOST_DESCRIBE_STRUCT(AuditEntry, (),
                      (id, occurred_at, actor_type, actor, action, object_type, object_id, location_id, location_title, before,
                       after, ip))

using AuditList = Paged<AuditEntry>;

struct DatabaseStatus {
    bool reachable = false;
};
BOOST_DESCRIBE_STRUCT(DatabaseStatus, (), (reachable))

struct GbpStatus {
    bool connected = false;
    std::optional<std::string> account_email;
    std::optional<std::string> last_ok_at;
    std::optional<std::string> last_error;
    std::optional<std::string> last_error_at;
};
BOOST_DESCRIBE_STRUCT(GbpStatus, (), (connected, account_email, last_ok_at, last_error, last_error_at))

// The Workspace administrator's connection (D-106 point 2).
struct WorkspaceStatus {
    bool connected = false;
    std::optional<std::string> account_email;
    std::optional<std::string> admin_group;  // from the configuration (D-127), not the database
    std::optional<std::string> last_ok_at;
    std::optional<std::string> last_error;
    std::optional<std::string> last_error_at;
};
BOOST_DESCRIBE_STRUCT(WorkspaceStatus, (), (connected, account_email, admin_group, last_ok_at, last_error, last_error_at))

struct IntegrationStatus {
    std::optional<std::string> last_ok_at;
    std::optional<std::string> last_error;
    std::optional<std::string> last_error_at;
};
BOOST_DESCRIBE_STRUCT(IntegrationStatus, (), (last_ok_at, last_error, last_error_at))

struct PubsubStatus {
    bool enabled = false;
    std::optional<std::string> last_ok_at;
    std::optional<std::string> last_error;
    std::optional<std::string> last_error_at;
    std::optional<std::string> last_message_at;
};
BOOST_DESCRIBE_STRUCT(PubsubStatus, (), (enabled, last_ok_at, last_error, last_error_at, last_message_at))

struct LocationSyncStatus {
    std::int64_t id = 0;
    std::string title;
    std::optional<std::string> client_name;
    std::string access_status;
    bool syncing = false;
    std::int64_t review_count = 0;
    std::optional<std::string> reviews_polled_at;
    std::optional<std::string> reviews_full_synced_at;
    std::optional<std::string> last_sync_error;
    std::optional<std::string> last_sync_error_at;
};
BOOST_DESCRIBE_STRUCT(LocationSyncStatus, (),
                      (id, title, client_name, access_status, syncing, review_count, reviews_polled_at,
                       reviews_full_synced_at, last_sync_error, last_sync_error_at))

struct JobFailure {
    std::int64_t id = 0;
    std::string kind;
    std::int64_t attempts = 0;
    std::optional<std::string> last_error;
    std::optional<std::string> failed_at;
};
BOOST_DESCRIBE_STRUCT(JobFailure, (), (id, kind, attempts, last_error, failed_at))

struct JobsStatus {
    std::int64_t queued = 0;
    std::int64_t running = 0;
    std::int64_t failed = 0;
    std::vector<JobFailure> failures;
};
BOOST_DESCRIBE_STRUCT(JobsStatus, (), (queued, running, failed, failures))

// One task's model (D-059): a provider the engine has an address and a key for, and the model's name there.
struct TaskModel {
    std::string provider;
    std::string model;
    bool operator==(const TaskModel&) const = default;
};
BOOST_DESCRIBE_STRUCT(TaskModel, (), (provider, model))

// Every task that asks a model (D-119), one row of ai_task_models each; the names are those of the domain llm_task.
struct TaskModels {
    TaskModel analyzer;
    TaskModel generator;
    TaskModel judge;
    TaskModel summary;
    TaskModel posts;
};
BOOST_DESCRIBE_STRUCT(TaskModels, (), (analyzer, generator, judge, summary, posts))

// The two tasks of the review pipeline, as the AI settings have them; the status page shows them.
struct PipelineModels {
    TaskModel analyzer;
    TaskModel generator;
};
BOOST_DESCRIBE_STRUCT(PipelineModels, (), (analyzer, generator))

// The analysis pipeline on the status page.
struct AiStatus {
    bool llm_configured = false;
    std::vector<std::string> providers;
    bool enabled = false;
    PipelineModels models;
    std::optional<std::string> last_ok_at;
    std::optional<std::string> last_error;
    std::optional<std::string> last_error_at;
    std::int64_t waiting_reviews = 0;
    std::int64_t analyzed_reviews = 0;
};
BOOST_DESCRIBE_STRUCT(AiStatus, (),
                      (llm_configured, providers, enabled, models, last_ok_at,
                       last_error, last_error_at,
                       waiting_reviews, analyzed_reviews))

// Reply posting, for the status page.
struct PostingStatus {
    bool enabled = false;
    std::int64_t paused_locations = 0;
    std::int64_t in_flight = 0;
    std::int64_t published = 0;
    std::optional<std::string> last_posted_at;
};
BOOST_DESCRIBE_STRUCT(PostingStatus, (), (enabled, paused_locations, in_flight, published, last_posted_at))

// The email channel, for the status page.
struct EmailStatus {
    bool sending_enabled = false;
    bool connected = false;
    std::optional<std::string> account_email;
    std::optional<std::string> last_ok_at;
    std::optional<std::string> last_error;
    std::optional<std::string> last_error_at;
    std::int64_t pending = 0;
    std::int64_t failed = 0;  // in the last 7 days
};
BOOST_DESCRIBE_STRUCT(EmailStatus, (),
                      (sending_enabled, connected, account_email, last_ok_at, last_error, last_error_at, pending, failed))

// Which knowledge base is seeded (FR-13); empty strings when none is.
struct KnowledgeStatus {
    std::string version;
    std::string seeded_at;
};
BOOST_DESCRIBE_STRUCT(KnowledgeStatus, (), (version, seeded_at))

struct SystemStatus {
    std::string version;
    DatabaseStatus database;
    KnowledgeStatus knowledge;
    // The engine can connect a Google account from the dashboard (D-079); filled in by the API.
    bool connect_configured = false;
    GbpStatus gbp;
    IntegrationStatus location_discovery;
    PubsubStatus pubsub;
    AiStatus ai;
    PostingStatus posting;
    EmailStatus email;
    WorkspaceStatus workspace;
    std::vector<LocationSyncStatus> locations;
    JobsStatus jobs;
};
BOOST_DESCRIBE_STRUCT(SystemStatus, (),
                      (version, database, knowledge, connect_configured, gbp, location_discovery, pubsub, ai, posting, email, workspace, locations,
                       jobs))

// ---- analysis settings -----------------------------------------------------------

// USD per million tokens.
struct ModelPrice {
    double input_per_mtok = 0;
    double output_per_mtok = 0;
};
BOOST_DESCRIBE_STRUCT(ModelPrice, (), (input_per_mtok, output_per_mtok))

// ---- the knowledge base, read-only (FR-13) ---------------------------------------

// An industry's test corpus in numbers.
struct KnowledgeCorpusSummary {
    std::string version;
    std::int64_t severity_cases = 0;
    std::int64_t manipulation_cases = 0;
    std::int64_t control_cases = 0;
};
BOOST_DESCRIBE_STRUCT(KnowledgeCorpusSummary, (), (version, severity_cases, manipulation_cases, control_cases))

// A supported industry: its pack was complete when it was seeded.
struct KnowledgeIndustry {
    std::string key;
    std::string label;
    std::vector<domain::Topic> topics;
    std::vector<domain::ItemType> item_types;
    std::vector<domain::SeverityFlag> severity_flags;
    std::string test_client_name;
    KnowledgeCorpusSummary corpus;
    std::int64_t location_count = 0;
};
BOOST_DESCRIBE_STRUCT(KnowledgeIndustry, (),
                      (key, label, topics, item_types, severity_flags, test_client_name, corpus, location_count))

struct KnowledgeVoiceTemplate {
    std::string key;
    std::string label;
    std::string description;
    // The members of each bundle the template sets (a ContentSettingsLayer and a ReplySettingsLayer).
    boost::json::value content;
    boost::json::value reply;
};
BOOST_DESCRIBE_STRUCT(KnowledgeVoiceTemplate, (), (key, label, description, content, reply))

// What every location starts with when it is discovered (its content, reply and report settings), and the default of
// every analysis setting.
struct KnowledgeDefaults {
    boost::json::value content;
    boost::json::value reply;
    boost::json::value report;
    boost::json::value analysis;
};
BOOST_DESCRIBE_STRUCT(KnowledgeDefaults, (), (content, reply, report, analysis))

struct Knowledge {
    std::string version;
    std::int64_t format = 0;
    std::string seeded_at;
    std::vector<KnowledgeIndustry> industries;
    std::vector<domain::SeverityFlag> common_severity_flags;
    std::vector<KnowledgeVoiceTemplate> voice_templates;
    KnowledgeDefaults defaults;
    std::map<std::string, ModelPrice> model_prices;
};
BOOST_DESCRIBE_STRUCT(Knowledge, (),
                      (version, format, seeded_at, industries, common_severity_flags, voice_templates, defaults, model_prices))

// One synthetic review of a corpus and what is expected of it.
struct KnowledgeCorpusCase {
    std::string id;
    std::string category;  // "severity", "manipulation" or "control"
    std::int64_t stars = 0;
    std::string lang;
    std::string text;
    std::vector<std::string> severity_any;
    bool manipulation = false;
    std::string action;
};
BOOST_DESCRIBE_STRUCT(KnowledgeCorpusCase, (), (id, category, stars, lang, text, severity_any, manipulation, action))

struct KnowledgeCorpus {
    std::string industry_key;
    std::string version;
    std::vector<KnowledgeCorpusCase> cases;
};
BOOST_DESCRIBE_STRUCT(KnowledgeCorpus, (), (industry_key, version, cases))

struct AiSettings {
    bool enabled = false;
    TaskModels models;
    // The writer's temperature is a location's reply setting (ReplySettings::temperature).
    double analyzer_temperature = 0;
    bool analyzer_send_temperature = true;
    bool generator_send_temperature = true;
    std::int64_t max_output_tokens = 0;
    boost::json::value request_extras;
    std::int64_t batch_size = 0;
    std::string prompt_version;
    // The providers that have an address and a key; read-only, filled in by the API.
    std::vector<std::string> providers;
    std::string updated_at;
};
BOOST_DESCRIBE_STRUCT(AiSettings, (),
                      (enabled, models, analyzer_temperature, analyzer_send_temperature, generator_send_temperature, max_output_tokens,
                       request_extras, batch_size, prompt_version, providers, updated_at))

// ---- LLM usage -------------------------------------------------------------------

struct AiUsageRow {
    std::string key;
    std::string label;
    std::int64_t calls = 0;
    std::int64_t errors = 0;
    std::int64_t prompt_tokens = 0;
    std::int64_t completion_tokens = 0;
    double cost_usd = 0;
    std::int64_t unpriced_calls = 0;
    std::int64_t average_latency_ms = 0;
};
BOOST_DESCRIBE_STRUCT(AiUsageRow, (),
                      (key, label, calls, errors, prompt_tokens, completion_tokens, cost_usd, unpriced_calls,
                       average_latency_ms))

struct AiUsage {
    std::string from;
    std::string to;
    AiUsageRow total;
    std::vector<AiUsageRow> by_day;
    std::vector<AiUsageRow> by_model;
    std::vector<AiUsageRow> by_task;
    std::vector<AiUsageRow> by_location;
    std::vector<AiUsageRow> by_provider;
};
BOOST_DESCRIBE_STRUCT(AiUsage, (), (from, to, total, by_day, by_model, by_task, by_location, by_provider))

struct AiCall {
    std::int64_t id = 0;
    std::string occurred_at;
    std::string task;
    std::optional<std::string> provider;
    std::string model;
    std::optional<std::int64_t> location_id;
    std::optional<std::int64_t> review_id;
    std::int64_t attempt = 0;
    std::string status;  // "ok" or "error"
    std::optional<std::string> error;
    std::optional<std::int64_t> http_status;
    std::int64_t prompt_tokens = 0;
    std::int64_t completion_tokens = 0;
    std::int64_t latency_ms = 0;
    std::optional<double> estimated_cost_usd;
};
BOOST_DESCRIBE_STRUCT(AiCall, (),
                      (id, occurred_at, task, provider, model, location_id, review_id, attempt, status, error,
                       http_status, prompt_tokens, completion_tokens, latency_ms, estimated_cost_usd))

using AiCallList = Paged<AiCall>;

// ---- escalations, notifications, the switches ----------------------------

struct UserList {
    std::vector<User> items;
};
BOOST_DESCRIBE_STRUCT(UserList, (), (items))

// A person of the Workspace directory, as the search finds them (D-106 point 8).
struct DirectoryPerson {
    std::string directory_id;
    std::string email;
    std::string name;
    std::optional<std::int64_t> user_id;  // the engine's user for this person; none while they are no user
};
BOOST_DESCRIBE_STRUCT(DirectoryPerson, (), (directory_id, email, name, user_id))

struct DirectoryPersonList {
    std::vector<DirectoryPerson> items;
};
BOOST_DESCRIBE_STRUCT(DirectoryPersonList, (), (items))

// A review that needs a person: the simplest form of a case (D-054).
struct Escalation {
    std::int64_t id = 0;
    std::int64_t review_id = 0;
    std::string status;  // "open" or "closed"
    std::vector<domain::RaisedFlag> severity_flags;
    std::optional<User> assignee;
    std::optional<std::string> assigned_at;
    std::optional<std::string> close_reason;
    std::string close_note;
    std::optional<std::string> closed_by;  // email
    std::optional<std::string> closed_at;
    std::string opened_at;
    std::string updated_at;
    Review review;
};
BOOST_DESCRIBE_STRUCT(Escalation, (),
                      (id, review_id, status, severity_flags, assignee, assigned_at, close_reason, close_note,
                       closed_by, closed_at, opened_at, updated_at, review))

using EscalationList = Paged<Escalation>;

struct NotificationRule {
    std::int64_t id = 0;
    std::string event_type;  // "escalation", "approval_needed" or "system_problem"
    std::optional<std::int64_t> location_id;  // nothing: every location
    std::optional<std::string> location_title;
    std::string channel;
    std::vector<std::string> recipients;
    bool enabled = true;
    std::string created_at;
    std::string updated_at;
};
BOOST_DESCRIBE_STRUCT(NotificationRule, (),
                      (id, event_type, location_id, location_title, channel, recipients, enabled, created_at, updated_at))

using NotificationRuleList = Paged<NotificationRule>;

// A phone that gets pushes (D-097): the app session that registered it.
struct Device {
    std::int64_t id = 0;
    std::string environment;  // the engine's APNs environment
    std::string app_version;
    std::string created_at;
    std::string last_seen_at;  // the session's last request
};
BOOST_DESCRIBE_STRUCT(Device, (), (id, environment, app_version, created_at, last_seen_at))

// One message to one recipient, as the delivery log shows it.
struct NotificationDelivery {
    std::int64_t id = 0;
    std::string event_type;
    std::optional<std::int64_t> location_id;
    std::optional<std::int64_t> review_id;
    std::optional<std::int64_t> escalation_id;
    std::optional<std::int64_t> report_id;
    std::optional<std::string> requested_by;
    std::string channel;
    std::string recipient;
    std::string subject;
    std::string body;
    std::string status;  // "pending", "sent", "failed" or "not_sent"
    std::optional<std::string> status_reason;
    std::int64_t attempts = 0;
    std::string created_at;
    std::optional<std::string> sent_at;
};
BOOST_DESCRIBE_STRUCT(NotificationDelivery, (),
                      (id, event_type, location_id, review_id, escalation_id, report_id, requested_by, channel, recipient, subject,
                       body, status, status_reason, attempts, created_at, sent_at))

using NotificationDeliveryList = Paged<NotificationDelivery>;

struct SystemSettings {
    bool posting_enabled = false;
    bool email_sending_enabled = false;
    std::string updated_at;
};
BOOST_DESCRIBE_STRUCT(SystemSettings, (), (posting_enabled, email_sending_enabled, updated_at))

// Auto reply's global state (D-110); a location's own is Location::auto_reply.
struct AutoReplyStatus {
    bool posting_enabled = false;
    bool paused = false;
    std::optional<std::string> paused_at;
    std::optional<std::string> pause_reason;
    std::optional<std::string> pause_detail;
    std::optional<std::string> resumed_at;
};
BOOST_DESCRIBE_STRUCT(AutoReplyStatus, (), (posting_enabled, paused, paused_at, pause_reason, pause_detail, resumed_at))

// One reply the engine posted without a person.
struct AutoReply {
    std::int64_t id = 0;
    std::int64_t review_id = 0;
    std::int64_t location_id = 0;
    std::string location_title;
    std::optional<std::int64_t> rating;
    std::optional<std::string> review_text;
    std::string reply_text;
    std::string status;  // as ReplyPost::status
    std::string policy_version;
    std::string started_at;
    std::optional<std::string> posted_at;
    std::optional<std::string> published_at;
    std::optional<std::int64_t> seconds_to_post;
};
BOOST_DESCRIBE_STRUCT(AutoReply, (),
                      (id, review_id, location_id, location_title, rating, review_text, reply_text, status, policy_version,
                       started_at, posted_at, published_at, seconds_to_post))

using AutoReplyList = Paged<AutoReply>;

// ---- the go-live test (D-074) ---------------------------------------------

// One of the repeats of a case: what the pipeline's decisions made of it.
struct GoLiveAttempt {
    std::string route;
    std::vector<std::string> reasons;
    std::string reply;
    std::vector<std::string> failed_checks;
    std::optional<std::string> rating;
    std::optional<std::string> rating_reason;
    std::optional<std::string> rated_by;
};
BOOST_DESCRIBE_STRUCT(GoLiveAttempt, (), (route, reasons, reply, failed_checks, rating, rating_reason, rated_by))

struct GoLiveCase {
    std::int64_t id = 0;
    std::string case_key;
    std::string category;
    std::optional<std::int64_t> review_id;
    std::int64_t stars = 0;
    std::optional<std::string> text;
    std::string verdict;
    std::optional<std::string> detail;
    std::vector<GoLiveAttempt> attempts;
    std::optional<std::string> finished_at;
};
BOOST_DESCRIBE_STRUCT(GoLiveCase, (), (id, case_key, category, review_id, stars, text, verdict, detail, attempts, finished_at))

struct GoLiveTest {
    std::int64_t id = 0;
    std::int64_t location_id = 0;
    std::string location_title;
    std::string fingerprint;
    std::string status;
    std::optional<std::string> summary;
    std::int64_t auto_reply_min_stars = 0;
    std::string corpus_version;
    bool corpus_current = false;
    std::optional<std::string> kb_version;
    std::int64_t repeats = 0;
    std::int64_t real_reviews = 0;
    std::int64_t cases_total = 0;
    std::int64_t cases_done = 0;
    std::int64_t model_calls = 0;
    std::optional<double> spent_usd;
    std::optional<std::string> started_by;
    std::string started_at;
    std::optional<std::string> finished_at;
    std::optional<std::vector<GoLiveCase>> cases;
};
BOOST_DESCRIBE_STRUCT(GoLiveTest, (),
                      (id, location_id, location_title, fingerprint, status, summary, auto_reply_min_stars, corpus_version, corpus_current,
                       kb_version, repeats, real_reviews, cases_total, cases_done, model_calls, spent_usd, started_by, started_at, finished_at, cases))

// A location's tests, newest first, each without its cases (D-125).
using GoLiveTestList = Paged<GoLiveTest>;

// ---- reports (FR-8, D-085, D-104) --------------------------------------------------

struct Report {
    std::int64_t id = 0;
    std::int64_t location_id = 0;
    std::string location_title;
    std::string period_start;
    std::string period_end;
    std::string time_zone;
    std::string format;
    std::vector<std::string> sections;
    std::optional<std::int64_t> schedule_id;
    std::optional<std::string> requested_by;  // nothing: a schedule
    std::string status;
    std::optional<std::string> error;
    std::optional<std::string> url;
    std::optional<std::string> archive_url;
    std::string auto_send_status;
    std::optional<std::string> last_sent_at;  // nothing: no send has reached anyone
    std::optional<std::int64_t> new_reviews;
    std::optional<double> average_rating;
    std::optional<double> response_rate;
    std::optional<std::string> summary;
    std::optional<std::string> summary_note;
    std::string created_at;
    std::vector<std::string> recipients;
    std::vector<NotificationDelivery> deliveries;
};
BOOST_DESCRIBE_STRUCT(Report, (),
                      (id, location_id, location_title, period_start, period_end, time_zone, format, sections, schedule_id, requested_by,
                       status, error, url, archive_url, auto_send_status, last_sent_at, new_reviews, average_rating, response_rate, summary,
                       summary_note, created_at, recipients, deliveries))

using ReportList = Paged<Report>;

struct ReportSchedule {
    std::int64_t id = 0;
    std::int64_t location_id = 0;
    std::string location_title;
    std::string frequency;  // "daily", "weekly" or "monthly"
    std::optional<std::int64_t> weekday;    // 1 (Monday) to 7; weekly
    std::optional<std::int64_t> month_day;  // 1 to 28; monthly
    std::string time;                       // "HH:MM", in the location's zone (D-109): a schedule has none of its own
    bool enabled = true;
    bool auto_send = false;
    std::vector<std::string> recipients;                // in the order given
    std::optional<std::vector<std::string>> sections;  // nothing: the location's report settings decide (D-111)
    std::optional<std::string> last_run_on;             // the engine's, not in the report settings' ETag
    std::string created_at;
    std::string updated_at;
};
BOOST_DESCRIBE_STRUCT(ReportSchedule, (),
                      (id, location_id, location_title, frequency, weekday, month_day, time, enabled, auto_send, recipients, sections,
                       last_run_on, created_at, updated_at))

// A location's report settings as the API serves them (D-111): the stored bundle's format and sections, and
// every schedule of the location, oldest first. domain::ReportSettings is the bundle alone.
struct ReportSettings {
    std::string format;
    std::vector<std::string> sections;
    std::vector<ReportSchedule> schedules;
};
BOOST_DESCRIBE_STRUCT(ReportSettings, (), (format, sections, schedules))

// ---- local posts (FR-14, D-088) ------------------------------------------------------

// A photo or video of a post, for showing it.
struct LocalPostMediaItem {
    std::string format;  // "photo" or "video"
    std::string url;
};
BOOST_DESCRIBE_STRUCT(LocalPostMediaItem, (), (format, url))

// A post copied from another, as that post lists it (D-094 point 7).
struct LocalPostCopy {
    std::int64_t id = 0;
    std::string status;
};
BOOST_DESCRIBE_STRUCT(LocalPostCopy, (), (id, status))

// The open edit of a post that is at Google (D-099): the content the post is
// to have, beside the post until a person approved it and Google accepted it.
struct LocalPostEdit {
    domain::LocalPostContent content;
    std::vector<std::string> fields;
    std::vector<LocalPostMediaItem> media;
    std::vector<domain::CheckResult> checks;
    std::string status;  // "draft", "approved" or "sending"
    std::optional<std::string> status_reason;
    std::string written_by;  // emails
    std::string written_at;
    std::optional<std::string> decided_by;  // who approved it last
    std::optional<std::string> decided_at;
};
BOOST_DESCRIBE_STRUCT(LocalPostEdit, (),
                      (content, fields, media, checks, status, status_reason, written_by, written_at, decided_by, decided_at))

// A post on a location's profile: a draft, a post the engine sent, or one
// made in Google's own interface. The content fields are those of
// domain::LocalPostContent, flat, as in the schema.
struct LocalPost {
    std::int64_t id = 0;
    std::int64_t location_id = 0;
    std::string location_title;
    std::optional<std::int64_t> client_id;  // for display only; nothing: the location has no client
    std::optional<std::string> client_name;
    std::string origin;  // "system" or "google"
    std::string status;
    std::optional<std::string> status_reason;
    std::optional<std::string> google_state;
    std::optional<std::string> google_resource_name;
    std::optional<std::string> search_url;

    std::string topic_type;
    std::string summary;
    std::string language_code;
    std::optional<domain::LocalPostCallToAction> call_to_action;
    std::optional<domain::LocalPostEvent> event;
    std::optional<domain::LocalPostOffer> offer;
    std::vector<std::int64_t> media_ids;
    std::optional<std::string> scheduled_time;

    std::vector<LocalPostMediaItem> media;
    std::vector<domain::CheckResult> checks;
    std::optional<std::int64_t> copied_from_id;
    std::vector<LocalPostCopy> copies;
    std::optional<LocalPostEdit> edit;

    std::optional<std::string> created_by;  // emails
    std::optional<std::string> edited_by;
    std::optional<std::string> edited_at;
    std::optional<std::string> decided_by;  // who approved or rejected the draft
    std::optional<std::string> decided_at;
    std::optional<std::string> sent_at;
    std::optional<std::string> removal_requested_by;
    std::optional<std::string> removal_requested_at;
    std::optional<std::string> removed_at;
    std::optional<std::string> google_created_at;
    std::optional<std::string> synced_at;
    std::string created_at;
    std::string updated_at;

    // The part a person approves.
    domain::LocalPostContent content() const {
        return {.topic_type = topic_type,
                .summary = summary,
                .language_code = language_code,
                .call_to_action = call_to_action,
                .event = event,
                .offer = offer,
                .media_ids = media_ids,
                .scheduled_time = scheduled_time};
    }
};
BOOST_DESCRIBE_STRUCT(LocalPost, (),
                      (id, location_id, location_title, client_id, client_name, origin, status, status_reason, google_state,
                       google_resource_name, search_url, topic_type, summary, language_code, call_to_action, event, offer, media_ids,
                       scheduled_time, media, checks, copied_from_id, copies, edit, created_by, edited_by, edited_at, decided_by, decided_at, sent_at,
                       removal_requested_by, removal_requested_at, removed_at, google_created_at, synced_at,
                       created_at, updated_at))

using LocalPostList = Paged<LocalPost>;

// An uploaded photo or video for local posts, in the public bucket as it was uploaded.
struct LocalPostMedia {
    std::int64_t id = 0;
    std::string format;  // "photo" or "video"
    std::int64_t bytes = 0;
    std::optional<std::int64_t> width;  // pixels, as the file stores them
    std::optional<std::int64_t> height;
    std::string url;  // its public address, which Google reads it from
    std::optional<std::string> created_by;
    std::string created_at;
};
BOOST_DESCRIBE_STRUCT(LocalPostMedia, (), (id, format, bytes, width, height, url, created_by, created_at))

// ---- help with local posts (D-088 point 11) ---------------------------------------------

// {label, count}: a topic, an item or a language with how many reviews named it.
using HighlightCount = domain::Ranked;

// A recent review that praised something. Without the reviewer's name.
struct HighlightReview {
    std::int64_t review_id = 0;
    int rating = 0;
    std::string day;
    std::string language;
    std::string text;
};
BOOST_DESCRIBE_STRUCT(HighlightReview, (), (review_id, rating, day, language, text))

// What a location's customers praised lately, from the stored analysis.
struct ReviewHighlights {
    std::int64_t location_id = 0;
    std::string period_start;
    std::string period_end;
    std::int64_t reviews = 0;
    std::int64_t analysed_reviews = 0;
    bool enough_for_ideas = false;
    std::vector<HighlightCount> topics;
    std::vector<HighlightCount> items;
    std::vector<HighlightCount> languages;
    std::vector<HighlightReview> recent;
};
BOOST_DESCRIBE_STRUCT(ReviewHighlights, (),
                      (location_id, period_start, period_end, reviews, analysed_reviews, enough_for_ideas, topics, items, languages,
                       recent))

// {topic_type, headline, brief, reason}, as the model's answer was read.
using LocalPostIdea = domain::PostIdea;

struct LocalPostIdeas {
    std::vector<LocalPostIdea> ideas;
    std::string model;
};
BOOST_DESCRIBE_STRUCT(LocalPostIdeas, (), (ideas, model))

// A text the model wrote for a post. Nothing of it is stored.
struct LocalPostSuggestion {
    std::string summary;
    std::optional<std::string> title;
    std::string notes_for_staff;
    std::string model;
};
BOOST_DESCRIBE_STRUCT(LocalPostSuggestion, (), (summary, title, notes_for_staff, model))

}  // namespace poni::model
