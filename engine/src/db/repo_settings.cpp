#include "db/repo_settings.hpp"

#include "core/etag.hpp"
#include "core/json.hpp"
#include "core/text.hpp"
#include "db/database.hpp"
#include "db/repo_go_live.hpp"
#include "db/sql.hpp"
#include "domain/posting_schedule.hpp"
#include "domain/prompts.hpp"

#include <boost/json/parse.hpp>
#include <boost/json/serialize.hpp>
#include <boost/json/value_from.hpp>

#include <algorithm>
#include <array>
#include <ranges>
#include <tuple>
#include <format>
#include <stdexcept>

namespace poni::repo {

using db::iso;
using db::text_array;
using db::to_timestamptz;

namespace {

boost::json::value json_column(const pqxx::field_ref& field) { return boost::json::parse(field.as<std::string>()); }

// Each bundle's columns, in member order: what a row is written with and the defaults are copied from.
constexpr std::string_view kContentColumns =
    "business_facts, base_style, emoji_allowed, emoji_max, emoji_preferred, words_to_avoid, style_notes, chinese_variant, "
    "english_variant, audience";
constexpr std::string_view kReplyColumns =
    "reply_languages, fallback_language, signature, sign_off_name, length, example_replies, promos_allowed, contact_allowed, "
    "temperature, auto_reply_min_stars, auto_reply_delay_min_minutes, auto_reply_delay_max_minutes, auto_reply_window_start, "
    "auto_reply_window_end, auto_reply_enabled, auto_reply_daily_cap, auto_reply_pause_after_failures";
constexpr std::string_view kReportColumns = "format, sections";

struct Bundle {
    std::string_view table;
    std::string_view name;  // as a person reads it
};
constexpr Bundle kContent{"content_settings", "content settings"};
constexpr Bundle kReply{"reply_settings", "reply settings"};
constexpr Bundle kReport{"report_settings", "report settings"};

// One bundle of the location as it is stored, read by column name; nothing if it has no row, and what is wrong
// if the row does not read as the bundle.
template <class T>
std::expected<std::optional<T>, std::string> read_bundle(pqxx::transaction_base& tx, const Bundle& bundle, std::int64_t location_id) {
    const auto rows =
        tx.exec(std::format("SELECT to_jsonb(s)::text FROM {} s WHERE location_id = $1", bundle.table), pqxx::params{location_id});
    if (rows.empty()) return std::optional<T>{};
    // Precise: a float8 must come out as the same double the column holds.
    boost::json::parse_options options;
    options.numbers = boost::json::number_precision::precise;
    auto parsed = core::from_json<T>(boost::json::parse(rows[0][0].view(), {}, options));
    if (!parsed) return std::unexpected(std::format("{}: {}", bundle.name, parsed.error()));
    return std::optional<T>(std::move(*parsed));
}

template <class T>
Result<T> bundle_for_api(pqxx::transaction_base& tx, const Bundle& bundle, std::int64_t location_id) {
    auto read = read_bundle<T>(tx, bundle, location_id);
    if (!read) return conflict("settings_incomplete", unreadable_settings(read.error()));
    if (!*read) return not_found("location");
    return std::move(**read);
}

bool lock_location(pqxx::transaction_base& tx, std::int64_t location_id) {
    return !tx.exec("SELECT 1 FROM locations WHERE id = $1 FOR UPDATE", pqxx::params{location_id}).empty();
}

template <class T>
Result<std::string> current_etag(pqxx::transaction_base& tx, const Bundle& bundle, std::int64_t location_id) {
    if (!lock_location(tx, location_id)) return not_found("location");
    auto stored = bundle_for_api<T>(tx, bundle, location_id);
    if (!stored) return std::unexpected(stored.error());
    return core::etag(editable(*stored));
}

// Writes the bundle's row: `values` are the members' SQL values in member order, from $2 on.
template <class T>
Result<T> replace_bundle(pqxx::transaction_base& tx, audit::Writer& audit, const Bundle& bundle, std::string_view columns,
                         std::string_view values, std::int64_t location_id, const T& settings, pqxx::params params) {
    auto stored = read_bundle<T>(tx, bundle, location_id);
    // An unreadable row is replaced: that is how a person repairs it.
    const bool unchanged = stored && *stored && editable(**stored) == editable(settings);
    if (unchanged) {
        audit.nothing_changed();
        return std::move(**stored);
    }
    const auto at = std::format("${}::timestamptz", params.size() + 1);
    params.append(to_timestamptz(audit.now()));
    std::string updates;
    for (const auto column : std::views::split(columns, std::string_view(", "))) {
        const std::string_view name(column.begin(), column.end());
        updates += std::format("{} = EXCLUDED.{}, ", name, name);
    }
    tx.exec(std::format("INSERT INTO {0} (location_id, {1}, created_at, updated_at) VALUES ($1, {2}, {3}, {3}) "
                        "ON CONFLICT (location_id) DO UPDATE SET {4}updated_at = EXCLUDED.updated_at",
                        bundle.table, columns, values, at, updates),
            params)
        .no_rows();
    const auto before = stored && *stored ? boost::json::value(editable(**stored)) : boost::json::value(nullptr);
    audit.record(std::format("{}.update", bundle.table), "location", location_id, {.before = before, .after = editable(settings)});
    auto written = read_bundle<T>(tx, bundle, location_id);
    if (!written || !*written) throw std::logic_error(std::format("the {} just written can't be read back", bundle.name));
    return std::move(**written);
}

}  // namespace

// ---- content, reply and report settings ----------------------------------------

std::expected<domain::ResolvedSettings, std::string> stored_settings(pqxx::transaction_base& tx, std::int64_t location_id) {
    auto content = read_bundle<domain::ContentSettings>(tx, kContent, location_id);
    if (!content) return std::unexpected(content.error());
    if (!*content) return std::unexpected(std::string("the location has no content settings"));
    auto reply = read_bundle<domain::ReplySettings>(tx, kReply, location_id);
    if (!reply) return std::unexpected(reply.error());
    if (!*reply) return std::unexpected(std::string("the location has no reply settings"));
    return domain::ResolvedSettings{.content = std::move(**content), .reply = std::move(**reply)};
}

std::string unreadable_settings(std::string_view why) { return std::format("The location's settings can't be read: {}.", why); }

Result<domain::ContentSettings> content_settings(pqxx::transaction_base& tx, std::int64_t location_id) {
    return bundle_for_api<domain::ContentSettings>(tx, kContent, location_id);
}

Result<domain::ReplySettings> reply_settings(pqxx::transaction_base& tx, std::int64_t location_id) {
    return bundle_for_api<domain::ReplySettings>(tx, kReply, location_id);
}

Result<domain::ReportSettings> report_settings(pqxx::transaction_base& tx, std::int64_t location_id) {
    return bundle_for_api<domain::ReportSettings>(tx, kReport, location_id);
}

boost::json::object editable(const domain::ContentSettings& settings) { return boost::json::value_from(settings).as_object(); }

boost::json::object editable(const domain::ReplySettings& settings) { return boost::json::value_from(settings).as_object(); }

boost::json::object editable(const domain::ReportSettings& settings) { return boost::json::value_from(settings).as_object(); }

Result<std::string> current_content_settings_etag(pqxx::transaction_base& tx, std::int64_t location_id) {
    return current_etag<domain::ContentSettings>(tx, kContent, location_id);
}

Result<std::string> current_reply_settings_etag(pqxx::transaction_base& tx, std::int64_t location_id) {
    return current_etag<domain::ReplySettings>(tx, kReply, location_id);
}

Result<std::string> current_report_settings_etag(pqxx::transaction_base& tx, std::int64_t location_id) {
    return current_etag<domain::ReportSettings>(tx, kReport, location_id);
}

Result<domain::ContentSettings> replace_content_settings(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id,
                                                         const domain::ContentSettings& body) {
    // The location's row is the lock, as auto_verdict's is: a save and a verdict don't interleave.
    if (!lock_location(tx, location_id)) return not_found("location");
    auto settings = body;
    settings.audience = std::string(text::trim(settings.audience));
    if (auto problem = domain::check_content_settings(settings)) return invalid(std::move(*problem));
    const auto values = std::format("$2, $3, $4, $5, {}, {}, {}, $9, $10, $11", text_array("$6"), text_array("$7"), text_array("$8"));
    auto saved = replace_bundle(tx, audit, kContent, kContentColumns, values, location_id, settings,
                                pqxx::params{location_id, settings.business_facts, settings.base_style, settings.emoji_allowed,
                                             settings.emoji_max, db::json_list(settings.emoji_preferred), db::json_list(settings.words_to_avoid),
                                             db::json_list(settings.style_notes), settings.chinese_variant, settings.english_variant,
                                             settings.audience});
    // Also when nothing changed, which corrects a stale value; a save starts and cancels no test (D-126).
    if (saved) refresh_go_live_status(tx, location_id);
    return saved;
}

Result<domain::ReplySettings> replace_reply_settings(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id,
                                                     const domain::ReplySettings& settings) {
    // The location's row is the lock, as auto_verdict's and update_location's are.
    const auto rows = tx.exec("SELECT enabled AND access_status = 'active', time_zone FROM locations WHERE id = $1 FOR UPDATE",
                              pqxx::params{location_id});
    if (rows.empty()) return not_found("location");
    if (auto problem = domain::check_reply_settings(settings)) return invalid(std::move(*problem));
    if (settings.auto_reply_enabled) {
        // What must hold while auto reply is on, checked on every save that leaves it on (D-110).
        // check_reply_settings has held the minimum to 4 or 5 and the timing to what can be used.
        if (!rows[0][0].as<bool>()) return invalid("Auto reply needs a location that is switched on and still accessible.");
        const auto zone = rows[0][1].as<std::string>();
        const auto timing = domain::posting_timing(settings);
        if (timing && timing->window && !domain::known_time_zone(zone)) {
            return invalid(std::format("The posting window needs the location's time zone, and '{}' is not known on this server.", zone));
        }
    }
    const auto before = read_bundle<domain::ReplySettings>(tx, kReply, location_id);
    const bool was_enabled = before && *before && (*before)->auto_reply_enabled;

    const auto values = std::format("{}, $3, $4, $5, $6::jsonb, {}, $8, $9, $10, $11, $12, $13, $14, $15, $16, $17, $18", text_array("$2"),
                                    text_array("$7"));
    auto saved = replace_bundle(tx, audit, kReply, kReplyColumns, values, location_id, settings,
                                pqxx::params{location_id, db::json_list(settings.reply_languages), settings.fallback_language,
                                             settings.signature, settings.sign_off_name,
                                             boost::json::serialize(boost::json::value_from(settings.length)),
                                             db::json_list(settings.example_replies), settings.promos_allowed, settings.contact_allowed,
                                             settings.temperature, settings.auto_reply_min_stars, settings.auto_reply_delay_min_minutes,
                                             settings.auto_reply_delay_max_minutes, settings.auto_reply_window_start,
                                             settings.auto_reply_window_end, settings.auto_reply_enabled, settings.auto_reply_daily_cap,
                                             settings.auto_reply_pause_after_failures});
    // Who switched auto reply on or off must stay easy to find: an entry of its own besides the save's.
    if (saved && settings.auto_reply_enabled != was_enabled) {
        audit.record(settings.auto_reply_enabled ? "location.auto_reply_enabled" : "location.auto_reply_disabled", "location", location_id,
                     {.before = {{"auto_reply_enabled", was_enabled}}, .after = {{"auto_reply_enabled", settings.auto_reply_enabled}}});
    }
    // Also when nothing changed, which corrects a stale value; a save starts and cancels no test (D-126).
    if (saved) refresh_go_live_status(tx, location_id);
    return saved;
}

Result<domain::ReportSettings> replace_report_settings(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id,
                                                       const domain::ReportSettings& settings) {
    if (!lock_location(tx, location_id)) return not_found("location");
    if (auto problem = domain::check_report_settings(settings)) return invalid(std::move(*problem));
    return replace_bundle(tx, audit, kReport, kReportColumns, std::format("$2, {}", text_array("$3")), location_id, settings,
                          pqxx::params{location_id, settings.format, db::json_list(settings.sections)});
}

void write_default_settings(pqxx::transaction_base& tx, std::int64_t location_id, core::TimePoint now) {
    for (const auto& [bundle, columns, defaults] : {std::tuple{kContent, kContentColumns, std::string_view("kb_content_defaults")},
                                                    std::tuple{kReply, kReplyColumns, std::string_view("kb_reply_defaults")},
                                                    std::tuple{kReport, kReportColumns, std::string_view("kb_report_defaults")}}) {
        const auto written = tx.exec(std::format("INSERT INTO {0} (location_id, {1}, created_at, updated_at) "
                                                 "SELECT $1, {1}, $2::timestamptz, $2::timestamptz FROM {2}",
                                                 bundle.table, columns, defaults),
                                     pqxx::params{location_id, to_timestamptz(now)});
        // Never a location without settings.
        if (written.affected_rows() != 1) {
            throw std::runtime_error(std::format("no knowledge base is seeded: there are no default {} to copy", bundle.name));
        }
    }
}

// ---- pipeline settings ---------------------------------------------------------

boost::json::object extras_for(const model::AiSettings& settings, std::string_view provider) {
    const auto* all = settings.request_extras.if_object();
    const auto* own = all ? all->if_contains(provider) : nullptr;
    return own && own->is_object() ? own->get_object() : boost::json::object{};
}

namespace {

// The tasks as the domain llm_task names them, with their place in TaskModels.
constexpr std::array<std::pair<std::string_view, model::TaskModel model::TaskModels::*>, 5> kTasks{{
    {"analyzer", &model::TaskModels::analyzer},
    {"generator", &model::TaskModels::generator},
    {"judge", &model::TaskModels::judge},
    {"summary", &model::TaskModels::summary},
    {"posts", &model::TaskModels::posts},
}};

// The tasks of `patch` that are given, with their place in TaskModels.
std::vector<std::pair<std::string_view, const model::TaskModel*>> given(const TaskModelsPatch& patch) {
    const std::array<const std::optional<model::TaskModel>*, 5> in_order{&patch.analyzer, &patch.generator, &patch.judge, &patch.summary,
                                                                        &patch.posts};
    std::vector<std::pair<std::string_view, const model::TaskModel*>> out;
    for (std::size_t i = 0; i < kTasks.size(); ++i) {
        if (*in_order[i]) out.emplace_back(kTasks[i].first, &**in_order[i]);
    }
    return out;
}

}  // namespace

std::optional<std::string> ai_settings_problem(pqxx::transaction_base& tx) {
    const auto missing = "; run `poni-tools seed`, which writes it from the knowledge base's defaults";
    if (tx.query_value<std::int64_t>("SELECT count(*) FROM ai_settings") != 1) return std::format("the AI settings have no row{}", missing);
    for (const auto& [task, member] : kTasks) {
        if (tx.exec("SELECT 1 FROM ai_task_models WHERE task = $1", pqxx::params{task}).empty()) {
            return std::format("the AI settings have no model for the task '{}'{}", task, missing);
        }
    }
    return std::nullopt;
}

model::AiSettings get_ai_settings(pqxx::transaction_base& tx) {
    const auto row = tx.exec(std::format("SELECT enabled, analyzer_temperature, analyzer_send_temperature, generator_send_temperature, "
                                         "max_output_tokens, request_extras::text, batch_size, {} FROM ai_settings",
                                         iso("updated_at")))
                         .one_row();
    model::AiSettings settings{.enabled = row[0].as<bool>(),
                               .models = {},
                               .analyzer_temperature = row[1].as<double>(),
                               .analyzer_send_temperature = row[2].as<bool>(),
                               .generator_send_temperature = row[3].as<bool>(),
                               .max_output_tokens = row[4].as<std::int64_t>(),
                               .request_extras = json_column(row[5]),
                               .batch_size = row[6].as<std::int64_t>(),
                               .prompt_version = std::string(domain::prompt_version()),
                               .providers = {},
                               .updated_at = row[7].as<std::string>()};
    std::size_t found = 0;
    for (const auto& task_row : tx.exec("SELECT task, provider, model FROM ai_task_models")) {
        const auto task = task_row[0].as<std::string>();
        const auto entry = std::ranges::find(kTasks, std::string_view(task), &decltype(kTasks)::value_type::first);
        if (entry == kTasks.end()) continue;
        settings.models.*(entry->second) = {.provider = task_row[1].as<std::string>(), .model = task_row[2].as<std::string>()};
        ++found;
    }
    if (found != kTasks.size()) {
        throw std::runtime_error(ai_settings_problem(tx).value_or("the AI settings have no model for a task"));
    }
    return settings;
}

boost::json::object editable(const model::AiSettings& settings) {
    return {{"enabled", settings.enabled},
            {"models", boost::json::value_from(settings.models)},
            {"analyzer_temperature", settings.analyzer_temperature},
            {"analyzer_send_temperature", settings.analyzer_send_temperature},
            {"generator_send_temperature", settings.generator_send_temperature},
            {"max_output_tokens", settings.max_output_tokens},
            {"request_extras", settings.request_extras},
            {"batch_size", settings.batch_size}};
}

Result<std::string> current_ai_settings_etag(pqxx::transaction_base& tx) {
    tx.exec("SELECT 1 FROM ai_settings FOR UPDATE").one_row();
    return core::etag(editable(get_ai_settings(tx)));
}

Result<model::AiSettings> update_ai_settings(pqxx::transaction_base& tx, audit::Writer& audit, const AiSettingsPatch& patch,
                                             const std::vector<std::string>& configured_providers) {
    tx.exec("SELECT 1 FROM ai_settings FOR UPDATE").one_row();
    const auto before = get_ai_settings(tx);
    auto after = before;
    if (patch.enabled) after.enabled = *patch.enabled;
    std::vector<std::pair<std::string_view, const model::TaskModel*>> tasks;
    if (patch.models) tasks = given(*patch.models);
    for (const auto& [task, chosen] : tasks) {
        const auto& member = std::ranges::find(kTasks, task, &decltype(kTasks)::value_type::first)->second;
        const auto& old = before.models.*member;
        auto& now = after.models.*member;
        now = {.provider = chosen->provider, .model = std::string(text::trim(chosen->model))};
        if (now.model.empty() || now.model.size() > 100) {
            return invalid(std::format("the {}'s model name must have 1 to 100 characters", task));
        }
        // A provider can only be chosen while it has an address and a key; one that was chosen earlier may stay.
        if (now.provider != old.provider && !std::ranges::contains(configured_providers, now.provider)) {
            return invalid(std::format("'{}' is not a configured model provider", now.provider));
        }
    }
    if (patch.analyzer_temperature) after.analyzer_temperature = *patch.analyzer_temperature;
    if (patch.analyzer_send_temperature) after.analyzer_send_temperature = *patch.analyzer_send_temperature;
    if (patch.generator_send_temperature) after.generator_send_temperature = *patch.generator_send_temperature;
    if (patch.max_output_tokens) after.max_output_tokens = *patch.max_output_tokens;
    if (patch.request_extras) after.request_extras = *patch.request_extras;
    if (patch.batch_size) after.batch_size = *patch.batch_size;

    if (after.request_extras.is_object()) {
        for (const auto& member : after.request_extras.get_object()) {
            if (!member.value().is_object()) return invalid("'request_extras' holds one object per provider name");
        }
    }
    if (!(after.analyzer_temperature >= 0 && after.analyzer_temperature <= 2)) return invalid("a temperature must be between 0 and 2");
    if (after.max_output_tokens < 100 || after.max_output_tokens > 8000) return invalid("'max_output_tokens' must be between 100 and 8000");
    if (after.batch_size < 0 || after.batch_size > 100) return invalid("'batch_size' must be between 0 and 100");
    if (boost::json::serialize(after.request_extras).size() > 2000) return invalid("'request_extras' is too large");

    const auto before_json = boost::json::value_from(before);
    if (boost::json::value_from(after) == before_json) {
        audit.nothing_changed();
        return before;
    }
    tx.exec("UPDATE ai_settings SET enabled = $1, analyzer_temperature = $2, analyzer_send_temperature = $3, "
            "generator_send_temperature = $4, max_output_tokens = $5, request_extras = $6::jsonb, batch_size = $7, "
            "updated_at = $8::timestamptz",
            pqxx::params{after.enabled, after.analyzer_temperature, after.analyzer_send_temperature, after.generator_send_temperature,
                         after.max_output_tokens, boost::json::serialize(after.request_extras), after.batch_size,
                         to_timestamptz(audit.now())})
        .no_rows();
    for (const auto& [task, member] : kTasks) {
        if (after.models.*member == before.models.*member) continue;
        tx.exec("UPDATE ai_task_models SET provider = $2, model = $3 WHERE task = $1",
                pqxx::params{task, (after.models.*member).provider, (after.models.*member).model})
            .no_rows();
    }
    auto stored = get_ai_settings(tx);
    audit.record({.action = "ai_settings.update",
                  .object_type = "ai_settings",
                  .object_id = "1",
                  .before = before_json,
                  .after = boost::json::value_from(stored)});
    // The models are in every location's fingerprint (D-126). The AI settings' row first, then the locations in id order.
    refresh_go_live_statuses(tx);
    return stored;
}

}  // namespace poni::repo
