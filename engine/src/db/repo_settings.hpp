// What the analysis pipeline is configured with, as the dashboard reads and
// edits it: a location's content, reply and report settings (D-107, D-111) and the
// pipeline's own settings. What these start from (industry
// profiles, voice templates, the defaults, model prices) is the knowledge
// base, which nobody edits (db/repo_knowledge.hpp, D-078). Blocking calls on
// a transaction the caller owns: run them through Database::run.
#pragma once

#include "core/clock.hpp"
#include "db/audit.hpp"
#include "db/failure.hpp"
#include "domain/models.hpp"
#include "domain/settings.hpp"

#include <boost/describe/class.hpp>
#include <boost/json/object.hpp>
#include <pqxx/pqxx>

#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <vector>

namespace poni::repo {

// ---- content, reply and report settings (D-107, D-111) --------------------------
//
// Three rows per location, one per bundle, each complete: what the location's
// replies, posts and reports are made with is those rows and nothing else. All
// are written from the knowledge base's defaults when the location is
// discovered, enabled or not (D-102), and each is replaced whole by a
// person's save. Nothing copies settings between locations, and a location's
// client has nothing to do with them.

// The location's content and reply bundles as they are stored. Nothing is merged in and
// nothing is filled in: the error says which bundle the location has no row
// of, or which member a row lacks.
std::expected<domain::ResolvedSettings, std::string> stored_settings(pqxx::transaction_base& tx, std::int64_t location_id);
// That error as a sentence for a person.
std::string unreadable_settings(std::string_view why);

// One bundle for the API: no such location (or no row) is not_found("location"), a row that
// can't be read is `settings_incomplete`, with the reason.
Result<domain::ContentSettings> content_settings(pqxx::transaction_base& tx, std::int64_t location_id);
Result<domain::ReplySettings> reply_settings(pqxx::transaction_base& tx, std::int64_t location_id);
Result<domain::ReportSettings> report_settings(pqxx::transaction_base& tx, std::int64_t location_id);

// Replaces one bundle of the location with this, whole. A bundle equal to the stored one changes nothing.
// The report settings are saved with the location's schedules (repo::replace_report_settings in
// db/repo_reports.hpp, D-111), which writes their bundle through write_report_bundle.
Result<domain::ContentSettings> replace_content_settings(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id,
                                                         const domain::ContentSettings& settings);
Result<domain::ReplySettings> replace_reply_settings(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id,
                                                     const domain::ReplySettings& settings);
// The report settings' format and sections, checked and written as one bundle. Takes no lock: its caller holds the
// location's report_settings row (repo::replace_report_settings).
Result<domain::ReportSettings> write_report_bundle(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id,
                                                   const domain::ReportSettings& settings);

// What a bundle's ETag covers (D-108): every member, in member order. The report settings' ETag covers their
// schedules too (repo::editable(const model::ReportSettings&), D-111); this one is what a save compares and records.
boost::json::object editable(const domain::ContentSettings& settings);
boost::json::object editable(const domain::ReplySettings& settings);
boost::json::object editable(const domain::ReportSettings& settings);
// Lock the location (FOR UPDATE, the lock the replace_* functions take) and give the ETag of the bundle it holds.
Result<std::string> current_content_settings_etag(pqxx::transaction_base& tx, std::int64_t location_id);
Result<std::string> current_reply_settings_etag(pqxx::transaction_base& tx, std::int64_t location_id);

// Part of discovering a location: it starts with the knowledge base's defaults of all three bundles, which the
// engine does not start without.
void write_default_settings(pqxx::transaction_base& tx, std::int64_t location_id, core::TimePoint now);

// ---- pipeline settings ---------------------------------------------------------

// The tasks a PATCH of the AI settings changes: a task that is given is given whole, its provider with its model.
struct TaskModelsPatch {
    std::optional<model::TaskModel> analyzer;
    std::optional<model::TaskModel> generator;
    std::optional<model::TaskModel> judge;
    std::optional<model::TaskModel> summary;
    std::optional<model::TaskModel> posts;
};
BOOST_DESCRIBE_STRUCT(TaskModelsPatch, (), (analyzer, generator, judge, summary, posts))

// The body of PATCH /api/ai/settings: what is given is changed.
struct AiSettingsPatch {
    std::optional<bool> enabled;
    std::optional<TaskModelsPatch> models;
    std::optional<double> analyzer_temperature;
    std::optional<bool> analyzer_send_temperature;
    std::optional<bool> generator_send_temperature;
    std::optional<std::int64_t> max_output_tokens;
    std::optional<boost::json::object> request_extras;
    std::optional<std::int64_t> batch_size;
};
BOOST_DESCRIBE_STRUCT(AiSettingsPatch, (),
                      (enabled, models, analyzer_temperature, analyzer_send_temperature, generator_send_temperature, max_output_tokens,
                       request_extras, batch_size))

// Why the engine cannot start on these AI settings: the row or a task's model is missing, which `poni-tools seed`
// writes from the knowledge base's defaults (D-119). None when they are there.
std::optional<std::string> ai_settings_problem(pqxx::transaction_base& tx);
// The AI settings; throws when a row is missing (ai_settings_problem says which).
model::AiSettings get_ai_settings(pqxx::transaction_base& tx);
// The extra request members of one provider, as `settings` holds them ("enable_thinking" is DashScope's;
// another provider may refuse it). Empty if it has none.
boost::json::object extras_for(const model::AiSettings& settings, std::string_view provider);
// `configured_providers`: the providers that have an address and a key, which is what a provider may be changed to.
Result<model::AiSettings> update_ai_settings(pqxx::transaction_base& tx, audit::Writer& audit, const AiSettingsPatch& patch,
                                             const std::vector<std::string>& configured_providers);
// What PATCH /api/ai/settings can set, in AiSettingsPatch's order, with the stored values: what their ETag covers
// (D-108). Not `providers` (the engine's configuration), `prompt_version` or `updated_at`.
boost::json::object editable(const model::AiSettings& settings);
// Locks the row (FOR UPDATE, the lock update_ai_settings takes) and gives the ETag of what it holds.
Result<std::string> current_ai_settings_etag(pqxx::transaction_base& tx);

}  // namespace poni::repo
