#include "db/repo_catalog.hpp"

#include "core/etag.hpp"
#include "core/text.hpp"
#include "db/database.hpp"
#include "db/repo_analysis.hpp"
#include "db/repo_auth.hpp"
#include "db/repo_auto_reply.hpp"
#include "db/repo_go_live.hpp"
#include "db/repo_knowledge.hpp"
#include "db/repo_notifications.hpp"
#include "db/repo_posting.hpp"
#include "db/repo_settings.hpp"
#include "domain/dates.hpp"
#include "domain/posting_schedule.hpp"
#include "jobs/queue.hpp"

#include <boost/json/serialize.hpp>
#include <boost/json/value_from.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <span>
#include <vector>

namespace poni::repo {

using db::iso;
using db::to_timestamptz;

namespace {

using OptString = std::optional<std::string>;

std::string trimmed(std::string_view s) {
    constexpr std::string_view ws = " \t\r\n";
    const auto first = s.find_first_not_of(ws);
    if (first == std::string_view::npos) return {};
    return std::string(s.substr(first, s.find_last_not_of(ws) - first + 1));
}

// ---- clients ---------------------------------------------------------------

std::string client_select() {
    return std::format(R"sql(
        SELECT c.id, c.name, c.contact_name, c.email, c.additional_emails, c.account_manager_email, c.account_manager_name, c.notes, c.archived,
               (SELECT count(*) FROM locations l WHERE l.client_id = c.id) AS location_count,
               (SELECT coalesce(jsonb_agg(l.id ORDER BY l.id), '[]') FROM locations l WHERE l.client_id = c.id) AS location_ids,
               {} AS created_at, {} AS updated_at
          FROM clients c)sql",
                       iso("c.created_at"), iso("c.updated_at"));
}

bool client_name_taken(pqxx::transaction_base& tx, const std::string& name, std::int64_t except_id) {
    return !tx.exec("SELECT 1 FROM clients WHERE lower(name) = lower($1) AND id <> $2", pqxx::params{name, except_id}).empty();
}

constexpr std::string_view kClientLimits = "A client needs a name and a contact name of 1 to 200 characters each; notes may be up to 5000 characters.";
constexpr std::string_view kClientEmails = "A client needs a valid \"email\"; \"additional_emails\" may hold up to 20 more valid addresses.";

struct ClientEmails {
    std::string email;
    std::vector<std::string> additional;
};

// The addresses as a client stores them, as a notification rule does: normalized, a repeat of any
// of them, the primary one included, dropped. Nothing if one is not valid or there are more than 20 others.
std::optional<ClientEmails> clean_client_emails(std::string_view email, const std::vector<std::string>& additional) {
    auto primary = normal_address(email);
    auto others = clean_recipients(additional, 0);
    if (!valid_email(primary) || !others) return std::nullopt;
    std::erase(*others, primary);
    return ClientEmails{std::move(primary), std::move(*others)};
}

// ---- locations -------------------------------------------------------------

// A location's auto reply state: the person's switch, then its own pause (the global one is not counted).
// A missing reply settings row is off, as auto_verdict decides.
constexpr std::string_view kAutoReplyState =
    "CASE WHEN NOT coalesce(rs.auto_reply_enabled, false) THEN 'off' WHEN l.auto_reply_paused_at IS NOT NULL THEN 'paused' ELSE 'on' END";

// `since`: the placeholder of the start of the daily cap's window. auto_reply.timing_problem is filled in after the read.
std::string location_select(std::string_view since) {
    return std::format(R"sql(
        SELECT l.id, l.google_location_id, l.google_account_id, l.client_id, c.name AS client_name, l.enabled, l.industry_key,
               to_char(l.analyze_from, 'YYYY-MM-DD') AS analyze_from, l.title, l.store_code,
               l.primary_category, l.address, l.locality, l.administrative_area, l.postal_code, l.region_code,
               l.phone, l.website_uri, l.maps_uri, l.access_status, {} AS access_lost_at, {} AS first_seen_at, {} AS last_seen_at,
               (SELECT count(*) FROM reviews r WHERE r.location_id = l.id AND r.removed_at IS NULL) AS review_count,
               (SELECT count(*) FROM reviews r WHERE r.location_id = l.id AND r.removed_at IS NULL AND r.reply_text IS NULL)
                   AS unreplied_count,
               (SELECT avg(r.rating)::float8 FROM reviews r WHERE r.location_id = l.id AND r.removed_at IS NULL) AS average_rating,
               {} AS reviews_polled_at, {} AS reviews_full_synced_at, l.last_sync_error, {} AS last_sync_error_at, l.posting_enabled,
               {} AS local_posts_synced_at, l.local_posts_sync_error, {} AS local_posts_sync_error_at, l.time_zone, l.go_live_status,
               jsonb_build_object(
                   'state', {}, 'pause_reason', l.auto_reply_pause_reason, 'pause_detail', l.auto_reply_pause_detail,
                   'paused_at', {}, 'resumed_at', {}, 'posted_last_24h', {},
                   'scheduled', (SELECT count(*) FROM reply_drafts d JOIN reviews r ON r.id = d.review_id
                                  WHERE r.location_id = l.id AND d.status = 'scheduled'),
                   'timing_problem', NULL, 'min_stars', rs.auto_reply_min_stars, 'daily_cap', rs.auto_reply_daily_cap,
                   'pause_after_failures', rs.auto_reply_pause_after_failures) AS auto_reply
          FROM locations l LEFT JOIN clients c ON c.id = l.client_id LEFT JOIN reply_settings rs ON rs.location_id = l.id)sql",
                       iso("l.access_lost_at"), iso("l.first_seen_at"), iso("l.last_seen_at"), iso("l.reviews_polled_at"),
                       iso("l.reviews_full_synced_at"), iso("l.last_sync_error_at"), iso("l.local_posts_synced_at"),
                       iso("l.local_posts_sync_error_at"), kAutoReplyState, iso("l.auto_reply_paused_at"), iso("l.auto_reply_resumed_at"),
                       auto_replies_since("l.id", since));
}

// Why auto reply can't use the reply settings' timing at a location in `zone`, if it can't. Reported, not
// thrown, so the dashboard can say what to fix.
std::optional<std::string> timing_problem(const domain::ReplySettings& settings, const std::string& zone) {
    const auto timing = domain::posting_timing(settings);
    if (!timing) return std::format("The reply policy's timing can't be used: {}.", timing.error());
    if (timing->window && !domain::known_time_zone(zone)) return std::format("The time zone '{}' is not known on this server.", zone);
    return std::nullopt;
}

// Fills in auto_reply.timing_problem from one read of the locations' reply settings, never one per location.
// A location without its reply settings row has its settings shown as null and says so here (D-110 point 6).
// It reads only the four timing columns, because `domain::posting_timing` reads only those members; the rest of the struct is left at its defaults.
void fill_timing_problems(pqxx::transaction_base& tx, std::span<model::Location> locations) {
    if (locations.empty()) return;
    std::vector<std::int64_t> ids;
    for (const auto& location : locations) ids.push_back(location.id);
    std::map<std::int64_t, domain::ReplySettings> timings;
    for (const auto& row : tx.exec("SELECT location_id, auto_reply_delay_min_minutes, auto_reply_delay_max_minutes, auto_reply_window_start, "
                                   "auto_reply_window_end FROM reply_settings "
                                   "WHERE location_id IN (SELECT jsonb_array_elements_text($1::jsonb)::bigint)",
                                   pqxx::params{db::json_list(ids)})) {
        auto& settings = timings[row["location_id"].as<std::int64_t>()];
        settings.auto_reply_delay_min_minutes = row["auto_reply_delay_min_minutes"].as<std::int64_t>();
        settings.auto_reply_delay_max_minutes = row["auto_reply_delay_max_minutes"].as<std::int64_t>();
        settings.auto_reply_window_start = row["auto_reply_window_start"].as<std::string>();
        settings.auto_reply_window_end = row["auto_reply_window_end"].as<std::string>();
    }
    for (auto& location : locations) {
        const auto found = timings.find(location.id);
        location.auto_reply.timing_problem = found == timings.end() ? std::optional<std::string>("The location's reply settings can't be read.")
                                                                    : timing_problem(found->second, location.time_zone);
    }
}

boost::json::value optional_json(const OptString& s) { return s ? boost::json::value(*s) : boost::json::value(nullptr); }

boost::json::object link_json(const std::optional<std::int64_t>& client_id, const OptString& client_name) {
    return {{"client_id", client_id ? boost::json::value(*client_id) : boost::json::value(nullptr)},
            {"client_name", optional_json(client_name)}};
}

std::string join_lines(const std::optional<std::vector<std::string>>& lines) {
    std::string out;
    for (const auto& line : lines.value_or(std::vector<std::string>{})) {
        if (!out.empty()) out += ", ";
        out += line;
    }
    return out;
}

constexpr std::string_view kBadAnalyzeFrom = "\"analyze_from\" must be a date, YYYY-MM-DD, or null.";

// Whether the day analysis starts from is a day the calendar has, or none.
bool is_day_or_none(const OptString& day) { return !day || domain::parse_report_day(*day); }

OptString non_empty(std::string s) { return s.empty() ? std::nullopt : OptString(std::move(s)); }

}  // namespace

// ---- clients -------------------------------------------------------------------

model::ClientList list_clients(pqxx::transaction_base& tx, const ClientFilter& filter) {
    db::Conditions where;
    if (filter.archived) where.add(std::format("c.archived = {}", where.bind(*filter.archived)));
    if (!filter.q.empty()) where.add(std::format("position(lower({}) in lower(c.name)) > 0", where.bind(filter.q)));
    return db::page<model::Client>(tx, client_select(), where, "lower(c.name), c.id", filter.page);
}

std::optional<model::Client> get_client(pqxx::transaction_base& tx, std::int64_t id) {
    return db::row_as<model::Client>(tx, client_select() + " WHERE c.id = $1", pqxx::params{id});
}

Result<model::Client> create_client(pqxx::transaction_base& tx, audit::Writer& audit, const NewClient& client, const AccountManager& manager) {
    const auto clean = trimmed(client.name);
    const auto contact = trimmed(client.contact_name);
    const auto notes = client.notes.value_or("");
    if (clean.empty() || text::length(clean) > 200 || contact.empty() || text::length(contact) > 200 || notes.size() > 5000) return invalid(std::string(kClientLimits));
    const auto emails = clean_client_emails(client.email, client.additional_emails.value_or(std::vector<std::string>{}));
    if (!emails) return invalid(std::string(kClientEmails));
    if (client_name_taken(tx, clean, 0)) return conflict("name_taken", "Another client already has this name.");

    const auto id = tx.query_value<std::int64_t>(
        std::format("INSERT INTO clients (name, email, additional_emails, notes, created_at, updated_at, account_manager_email, "
                    "account_manager_name, contact_name) VALUES ($1, $2, {}, $4, $5::timestamptz, $5::timestamptz, $6, $7, $8) RETURNING id",
                    db::text_array("$3")),
        pqxx::params{clean, emails->email, db::json_list(emails->additional), notes, to_timestamptz(audit.now()), manager.email, manager.name, contact});
    auto created = *get_client(tx, id);
    audit.record("client.create", "client", id, {.after = editable(created)});
    return created;
}

Result<model::Client> update_client(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t id, const ClientPatch& patch,
                                    const std::optional<AccountManager>& new_manager) {
    if (tx.exec("SELECT 1 FROM clients WHERE id = $1 FOR UPDATE", pqxx::params{id}).empty()) return not_found("client");
    const auto old = *get_client(tx, id);

    const auto name = patch.name ? trimmed(*patch.name) : old.name;
    const auto contact = patch.contact_name ? trimmed(*patch.contact_name) : old.contact_name;
    const auto notes = patch.notes.value_or(old.notes);
    const auto archived = patch.archived.value_or(old.archived);
    if (name.empty() || text::length(name) > 200 || contact.empty() || text::length(contact) > 200 || notes.size() > 5000) return invalid(std::string(kClientLimits));
    const auto emails = clean_client_emails(patch.email.value_or(old.email), patch.additional_emails.value_or(old.additional_emails));
    if (!emails) return invalid(std::string(kClientEmails));
    if (name != old.name && client_name_taken(tx, name, id)) return conflict("name_taken", "Another client already has this name.");
    const auto manager = new_manager.value_or(AccountManager{old.account_manager_email, old.account_manager_name});

    if (name == old.name && contact == old.contact_name && notes == old.notes && archived == old.archived && emails->email == old.email &&
        emails->additional == old.additional_emails && manager.email == old.account_manager_email &&
        manager.name == old.account_manager_name) {
        audit.nothing_changed();
        return old;
    }
    // Archiving changes the grouping only: its locations keep everything (D-102).
    tx.exec(std::format("UPDATE clients SET name = $2, email = $3, additional_emails = {}, notes = $5, archived = $6, "
                        "updated_at = $7::timestamptz, account_manager_email = $8, account_manager_name = $9, contact_name = $10 WHERE id = $1",
                        db::text_array("$4")),
            pqxx::params{id, name, emails->email, db::json_list(emails->additional), notes, archived, to_timestamptz(audit.now()),
                         manager.email, manager.name, contact})
        .no_rows();
    auto updated = *get_client(tx, id);
    audit.record(archived != old.archived ? (archived ? "client.archive" : "client.restore") : "client.update", "client", id,
                 {.before = editable(old), .after = editable(updated)});
    return updated;
}

boost::json::object editable(const model::Client& client) {
    return {{"name", client.name},
            {"contact_name", client.contact_name},
            {"email", client.email},
            {"additional_emails", boost::json::value_from(client.additional_emails)},
            {"account_manager_email", client.account_manager_email},
            {"notes", client.notes},
            {"archived", client.archived}};
}

Result<std::string> current_client_etag(pqxx::transaction_base& tx, std::int64_t id) {
    if (tx.exec("SELECT 1 FROM clients WHERE id = $1 FOR UPDATE", pqxx::params{id}).empty()) return not_found("client");
    return core::etag(editable(*get_client(tx, id)));
}

Result<void> delete_client(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t id) {
    // The client's row is the lock: a location can't be linked to it while it goes.
    if (tx.exec("SELECT 1 FROM clients WHERE id = $1 FOR UPDATE", pqxx::params{id}).empty()) return not_found("client");
    const auto client = *get_client(tx, id);
    for (const auto location : client.location_ids) {
        if (auto unlinked = update_location(tx, audit, location, {.client_id = std::nullopt}); !unlinked) return std::unexpected(unlinked.error());
    }
    tx.exec("DELETE FROM clients WHERE id = $1", pqxx::params{id}).no_rows();
    auto before = editable(client);
    before["location_ids"] = boost::json::value_from(client.location_ids);
    audit.record("client.delete", "client", id, {.before = std::move(before)});
    return {};
}

// ---- locations -----------------------------------------------------------------

model::LocationList list_locations(pqxx::transaction_base& tx, const LocationFilter& filter, core::TimePoint now) {
    db::Conditions where;
    const auto since = where.bind(to_timestamptz(now - kAutoReplyCapWindow));
    if (filter.client_id) where.add(std::format("l.client_id = {}", where.bind(*filter.client_id)));
    if (filter.enabled) where.add(std::format("l.enabled = {}", where.bind(*filter.enabled)));
    if (filter.auto_reply) where.add(std::format("{} = {}", kAutoReplyState, where.bind(*filter.auto_reply)));
    if (filter.go_live_status) where.add(std::format("l.go_live_status = {}", where.bind(*filter.go_live_status)));
    if (!filter.q.empty()) where.add(std::format("position(lower({}) in lower(l.title)) > 0", where.bind(filter.q)));
    auto out = db::page<model::Location>(tx, location_select(since), where, "lower(l.title), l.id", filter.page);
    fill_timing_problems(tx, out.items);
    return out;
}

std::optional<model::Location> get_location(pqxx::transaction_base& tx, std::int64_t id, core::TimePoint now) {
    auto location = db::row_as<model::Location>(tx, location_select("$2") + " WHERE l.id = $1",
                                                pqxx::params{id, to_timestamptz(now - kAutoReplyCapWindow)});
    if (location) fill_timing_problems(tx, std::span(&*location, 1));
    return location;
}

Result<model::Location> update_location(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t id, const LocationPatch& patch) {
    const auto rows = tx.exec(
        "SELECT l.client_id, c.name, l.posting_enabled, l.enabled, l.access_status, l.industry_key, "
        "to_char(l.analyze_from, 'YYYY-MM-DD'), coalesce(s.auto_reply_enabled, false) "
        "FROM locations l LEFT JOIN clients c ON c.id = l.client_id LEFT JOIN reply_settings s ON s.location_id = l.id "
        "WHERE l.id = $1 FOR UPDATE OF l",
        pqxx::params{id});
    if (rows.empty()) return not_found("location");
    const auto old_client = rows[0][0].as<std::optional<std::int64_t>>();
    const auto old_client_name = rows[0][1].as<OptString>();
    const auto old_posting = rows[0][2].as<bool>();
    const auto old_enabled = rows[0][3].as<bool>();
    const bool accessible = rows[0][4].as<std::string>() == "active";
    const auto old_industry = rows[0][5].as<OptString>();
    const auto old_from = rows[0][6].as<OptString>();
    const auto old_auto_reply = rows[0][7].as<bool>();
    const auto now = to_timestamptz(audit.now());

    // Check everything before writing anything: a refused request changes nothing.
    const auto industry = patch.industry_key.over(old_industry);
    // Only an industry the knowledge base supports can be given; one the location already has may stay.
    if (industry && industry != old_industry && !industry_supported(tx, *industry)) {
        return invalid("\"industry_key\" must be the key of an industry in the knowledge base, or null.");
    }
    const auto from = patch.analyze_from.over(old_from);
    if (!is_day_or_none(from)) return invalid(std::string(kBadAnalyzeFrom));
    const auto& client_id = patch.client_id.value();
    const bool new_client = patch.client_id.given() && client_id != old_client;
    OptString new_client_name;
    if (new_client && client_id) {
        const auto client = tx.exec("SELECT name FROM clients WHERE id = $1 AND NOT archived", pqxx::params{*client_id});
        if (client.empty()) return conflict("client_not_found", "That client doesn't exist or is archived.");
        new_client_name = client[0][0].as<std::string>();
    }
    const bool new_enabled = patch.enabled && *patch.enabled != old_enabled;
    if (new_enabled && *patch.enabled && !accessible) {
        return conflict("location_not_accessible", "The managing account no longer sees this location, so it can't be switched on.");
    }

    // What the location is told about itself, in one entry.
    boost::json::object before, after;
    const auto changed = [&](std::string_view name, boost::json::value was, boost::json::value is) {
        if (was == is) return;
        before[name] = std::move(was);
        after[name] = std::move(is);
    };
    changed("industry_key", optional_json(old_industry), optional_json(industry));
    changed("analyze_from", optional_json(old_from), optional_json(from));
    const bool new_fields = !after.empty();
    if (new_fields) {
        tx.exec("UPDATE locations SET industry_key = $2, analyze_from = $3::date, updated_at = $4::timestamptz WHERE id = $1",
                pqxx::params{id, industry, from, now})
            .no_rows();
        audit.record("location.update", "location", id, {.before = std::move(before), .after = std::move(after)});
    }
    if (new_client) {
        // Bookkeeping only (D-102): the location keeps its settings, switches, tests and reports.
        tx.exec("UPDATE locations SET client_id = $2, updated_at = $3::timestamptz WHERE id = $1", pqxx::params{id, client_id, now})
            .no_rows();
        audit.record(client_id ? "location.link" : "location.unlink", "location", id,
                     {.before = link_json(old_client, old_client_name), .after = link_json(client_id, new_client_name)});
    }
    if (new_enabled && *patch.enabled) {
        // Polled and fully synced at once (D-037 point 2); nothing else is switched on and no pause is lifted.
        tx.exec("UPDATE locations SET enabled = true, next_review_poll_at = $2::timestamptz, next_full_sync_at = $2::timestamptz, "
                "updated_at = $2::timestamptz WHERE id = $1",
                pqxx::params{id, now})
            .no_rows();
        audit.record("location.enable", "location", id, {.before = {{"enabled", false}}, .after = {{"enabled", true}}});
    } else if (new_enabled) {
        // Auto reply goes with it, and a person switches it on again (D-110): the
        // engine's one write to a setting, so the reply settings' ETag changes too.
        tx.exec("UPDATE locations SET enabled = false, updated_at = $2::timestamptz WHERE id = $1", pqxx::params{id, now}).no_rows();
        tx.exec("UPDATE reply_settings SET auto_reply_enabled = false, updated_at = $2::timestamptz WHERE location_id = $1",
                pqxx::params{id, now})
            .no_rows();
        audit.record("location.disable", "location", id,
                     {.before = {{"enabled", true}, {"auto_reply_enabled", old_auto_reply}},
                      .after = {{"enabled", false}, {"auto_reply_enabled", false}}});
    }

    const bool new_posting = patch.posting_enabled && *patch.posting_enabled != old_posting;
    if (new_posting) {
        tx.exec("UPDATE locations SET posting_enabled = $2, updated_at = $3::timestamptz WHERE id = $1",
                pqxx::params{id, *patch.posting_enabled, now})
            .no_rows();
        // Its own action name: who paused or resumed posting must be easy to find.
        audit.record(*patch.posting_enabled ? "location.posting_resumed" : "location.posting_paused", "location", id,
                     {.before = {{"posting_enabled", old_posting}}, .after = {{"posting_enabled", *patch.posting_enabled}}});
    }

    if (!new_fields && !new_client && !new_enabled && !new_posting) audit.nothing_changed();
    // An industry or the switch may change it; a switch-off stores pending (D-126).
    refresh_go_live_status(tx, id);
    return *get_location(tx, id, audit.now());
}

boost::json::object editable(const model::Location& location) {
    return {{"client_id", location.client_id ? boost::json::value(*location.client_id) : boost::json::value(nullptr)},
            {"enabled", location.enabled},
            {"industry_key", optional_json(location.industry_key)},
            {"analyze_from", optional_json(location.analyze_from)},
            {"posting_enabled", location.posting_enabled}};
}

Result<std::string> current_location_etag(pqxx::transaction_base& tx, std::int64_t id) {
    if (tx.exec("SELECT 1 FROM locations WHERE id = $1 FOR UPDATE", pqxx::params{id}).empty()) return not_found("location");
    // Any time: the tag does not read auto_reply.
    return core::etag(editable(*get_location(tx, id, core::TimePoint{})));
}

// ---- location discovery --------------------------------------------------------

void request_discovery(pqxx::transaction_base& tx, audit::Writer& audit) {
    jobs::sql::enqueue(tx, {.kind = std::string(kDiscoverLocationsKind), .max_attempts = 1}, audit.now());
    audit.record({.action = "location.discovery_requested", .object_type = "location"});
}

std::set<std::string> known_location_ids(pqxx::transaction_base& tx, const std::vector<std::string>& ids) {
    std::set<std::string> known;
    for (const auto& row : tx.exec("SELECT google_location_id FROM locations "
                                   "WHERE google_location_id IN (SELECT jsonb_array_elements_text($1::jsonb))",
                                   pqxx::params{db::json_list(ids)})) {
        known.insert(row[0].as<std::string>());
    }
    return known;
}

DiscoveryOutcome apply_discovery(pqxx::transaction_base& tx, const std::vector<SeenLocation>& seen,
                                 const std::vector<SeenLocation>& deferred, core::TimePoint now) {
    audit::Writer log{tx, audit::Actor::system("location-discovery"), now};
    const auto now_text = to_timestamptz(now);
    DiscoveryOutcome outcome;
    std::vector<std::string> seen_ids;

    // Once per location, not once per run: a location may wait for Maps for days.
    for (const auto& [account_id, location, zone] : deferred) {
        const auto location_id = gbp::strip_prefix(location.name, "locations/");
        if (!location_id) continue;
        const bool recorded = tx.query_value<bool>(
            "SELECT EXISTS (SELECT 1 FROM audit_log WHERE action = 'location.discovery_deferred' AND object_type = 'google_location' "
            "AND object_id = $1)",
            pqxx::params{*location_id});
        if (recorded) continue;
        // It is no row yet, so the entry names no location (audit_log_location_check leaves the type out).
        log.record({.action = "location.discovery_deferred",
                    .object_type = "google_location",
                    .object_id = *location_id,
                    .after = {{"google_location_id", *location_id},
                              {"google_account_id", account_id},
                              {"title", location.title.value_or(*location_id)},
                              {"reason", "not on Google Maps yet: no place id"}}});
    }

    for (const auto& [account_id, location, time_zone] : seen) {
        const auto location_id = gbp::strip_prefix(location.name, "locations/");
        if (!location_id || std::ranges::contains(seen_ids, *location_id)) continue;
        const auto existing = tx.exec(
            "SELECT id, access_status, google_account_id, title FROM locations WHERE google_location_id = $1 FOR UPDATE",
            pqxx::params{*location_id});
        // Google can list one location under two accounts: it is applied once a run, under the account it has when that
        // is among them (else the first listed), so that its account does not flip on every run.
        if (!existing.empty() && existing[0][2].as<std::string>() != account_id &&
            std::ranges::any_of(seen, [&](const SeenLocation& other) {
                return other.location.name == location.name && other.account_id == existing[0][2].as<std::string>();
            })) {
            continue;
        }
        seen_ids.push_back(*location_id);
        ++outcome.seen;

        const auto address = location.storefrontAddress.value_or(gbp::PostalAddress{});
        const auto metadata = location.metadata.value_or(gbp::LocationMetadata{});
        const auto title = location.title.value_or(*location_id);
        const pqxx::params fields{
            *location_id,
            account_id,
            title,
            location.storeCode,
            location.categories.value_or(gbp::Categories{}).primaryCategory.value_or(gbp::Category{}).displayName,
            non_empty(join_lines(address.addressLines)),
            address.locality,
            address.administrativeArea,
            address.postalCode,
            address.regionCode,
            location.phoneNumbers.value_or(gbp::PhoneNumbers{}).primaryPhone,
            location.websiteUri,
            metadata.placeId,
            metadata.mapsUri,
            boost::json::serialize(location.raw),
            now_text,
        };

        if (existing.empty()) {
            const auto id = tx.query_value<std::int64_t>(
                R"sql(
                INSERT INTO locations (google_location_id, google_account_id, title, store_code, primary_category, address,
                                       locality, administrative_area, postal_code, region_code, phone, website_uri,
                                       google_place_id, maps_uri, raw, first_seen_at, last_seen_at, updated_at, time_zone)
                VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12, $13, $14, $15::jsonb,
                        $16::timestamptz, $16::timestamptz, $16::timestamptz, $17)
                RETURNING id)sql",
                // Only the insert writes the zone: a known location keeps the one it was discovered with (D-109 point 7).
                pqxx::params{fields, time_zone});
            write_default_settings(tx, id, now);
            log.record("location.discovered", "location", id,
                       {.after = {{"title", title}, {"google_location_id", *location_id}, {"google_account_id", account_id}}});
            ++outcome.created;
            continue;
        }

        const auto id = existing[0][0].as<std::int64_t>();
        const bool was_lost = existing[0][1].as<std::string>() == "lost";
        const auto old_account = existing[0][2].as<std::string>();
        tx.exec(
              R"sql(
            UPDATE locations
               SET google_account_id = $2, title = $3, store_code = $4, primary_category = $5, address = $6,
                   locality = $7, administrative_area = $8, postal_code = $9, region_code = $10, phone = $11,
                   website_uri = $12, google_place_id = $13, maps_uri = $14, raw = $15::jsonb,
                   last_seen_at = $16::timestamptz, updated_at = $16::timestamptz,
                   missed_discoveries = 0, access_status = 'active', access_lost_at = NULL,
                   -- Back after a gap: poll at once.
                   next_review_poll_at = CASE WHEN access_status = 'lost' THEN $16::timestamptz ELSE next_review_poll_at END
             WHERE google_location_id = $1)sql",
              fields)
            .no_rows();
        // The title is the business's name in the prompts, so a new one is another configuration (D-126).
        if (existing[0][3].as<std::string>() != title) refresh_go_live_status(tx, id);
        if (was_lost) {
            log.record("location.access_restored", "location", id, {.before = {{"access_status", "lost"}}, .after = {{"access_status", "active"}}});
            ++outcome.restored;
        }
        if (old_account != account_id) {
            log.record("location.account_changed", "location", id,
                       {.before = {{"google_account_id", old_account}}, .after = {{"google_account_id", account_id}}});
        }
    }

    // One miss can be a hiccup on Google's side; two complete listings in a
    // row without the location means our access is gone.
    const auto missing = tx.exec(
        R"sql(
        UPDATE locations
           SET missed_discoveries = missed_discoveries + 1, updated_at = $2::timestamptz
         WHERE access_status = 'active'
           AND google_location_id NOT IN (SELECT jsonb_array_elements_text($1::jsonb))
        RETURNING id, title, missed_discoveries, enabled)sql",
        pqxx::params{db::json_list(seen_ids), now_text});
    for (const auto& row : missing) {
        if (row[2].as<int>() < 2) continue;
        const auto id = row[0].as<std::int64_t>();
        tx.exec("UPDATE locations SET access_status = 'lost', access_lost_at = $2::timestamptz WHERE id = $1",
                pqxx::params{id, now_text})
            .no_rows();
        log.record("location.access_lost", "location", id,
                   {.before = {{"access_status", "active"}}, .after = {{"access_status", "lost"}, {"title", row[1].as<std::string>()}}});
        // A location we work on that we can no longer reach is a system
        // problem (FR-7); one that is switched off is not.
        if (row[3].as<bool>()) {
            emit(tx,
                 {.type = std::string(kEventSystemProblem),
                  .key = std::format("location:{}:access_lost:{}", id, now_text),
                  .location_id = id,
                  .review_id = std::nullopt,
                  .subject = "Lost access to a location",
                  .body = std::format("The managing Google account can no longer see \"{}\": two location listings in a row did "
                                      "not include it. Its reviews are not synced and no reply can be posted until access is back.",
                                      row[1].as<std::string>()),
                  .link_path = "/#/status"},
                 now);
        }
        ++outcome.lost;
    }
    return outcome;
}

// ---- audit log and status ------------------------------------------------------

model::AuditList list_audit(pqxx::transaction_base& tx, const AuditFilter& filter) {
    db::Conditions where;
    if (!filter.action.empty()) where.add(std::format("a.action = {}", where.bind(filter.action)));
    if (!filter.object_type.empty()) where.add(std::format("a.object_type = {}", where.bind(filter.object_type)));
    if (!filter.object_id.empty()) where.add(std::format("a.object_id = {}", where.bind(filter.object_id)));
    if (!filter.actor.empty()) where.add(std::format("position(lower({}) in lower(a.actor)) > 0", where.bind(filter.actor)));
    if (filter.location_id) where.add(std::format("a.location_id = {}", where.bind(*filter.location_id)));
    if (!filter.admin && filter.visible_locations) {
        where.add(std::format("(a.location_id IN (SELECT jsonb_array_elements_text({}::jsonb)::bigint) OR a.object_type = 'client')",
                              where.bind(db::json_list(*filter.visible_locations))));
    } else if (!filter.admin) {
        where.add("(a.location_id IS NOT NULL OR a.object_type = 'client')");
    }
    return db::page<model::AuditEntry>(
        tx,
        std::format("SELECT a.id, {} AS occurred_at, a.actor_type, a.actor, a.action, a.object_type, a.object_id, "
                    "a.location_id, l.title AS location_title, a.before, a.after, a.ip "
                    "FROM audit_log a LEFT JOIN locations l ON l.id = a.location_id",
                    iso("a.occurred_at")),
        where, "a.occurred_at DESC, a.id DESC", filter.page);
}

model::SystemStatus system_status(pqxx::transaction_base& tx, core::TimePoint now) {
    model::SystemStatus status;
    status.database.reachable = true;
    if (const auto meta = knowledge_meta(tx)) status.knowledge = {.version = meta->version, .seeded_at = meta->seeded_at};

    const auto token = integration(tx, kGbpTokenStatus);
    const auto gbp = load_credential(tx, kGbpCredential);
    status.gbp = {.connected = gbp.has_value(),
                  .account_email = gbp ? gbp->account_email : std::nullopt,
                  .last_ok_at = token.last_ok_at,
                  .last_error = token.last_error,
                  .last_error_at = token.last_error_at};
    const auto discovery = integration(tx, kDiscoveryStatus);
    status.location_discovery = {.last_ok_at = discovery.last_ok_at, .last_error = discovery.last_error, .last_error_at = discovery.last_error_at};
    const auto pubsub = integration(tx, kPubsubStatus);
    status.pubsub = {.enabled = false,  // the API fills it in: the repository does not know the configuration
                     .last_ok_at = pubsub.last_ok_at,
                     .last_error = pubsub.last_error,
                     .last_error_at = pubsub.last_error_at,
                     .last_message_at = pubsub.last_message_at};
    status.ai = ai_status(tx);
    status.posting = posting_status(tx);
    status.email = email_status(tx, now);
    const auto directory = integration(tx, kWorkspaceStatus);
    const auto workspace = load_credential(tx, kWorkspaceCredential);
    status.workspace = {.connected = workspace.has_value(),
                        .account_email = workspace ? workspace->account_email : std::nullopt,
                        .last_ok_at = directory.last_ok_at,
                        .last_error = directory.last_error,
                        .last_error_at = directory.last_error_at};

    status.locations = db::rows_as<model::LocationSyncStatus>(
        tx, std::format(
                R"sql(
        SELECT l.id, l.title, c.name AS client_name, l.access_status, l.enabled AND l.access_status = 'active' AS syncing,
               (SELECT count(*) FROM reviews r WHERE r.location_id = l.id AND r.removed_at IS NULL) AS review_count,
               {} AS reviews_polled_at, {} AS reviews_full_synced_at, l.last_sync_error, {} AS last_sync_error_at
          FROM locations l LEFT JOIN clients c ON c.id = l.client_id
         ORDER BY lower(l.title), l.id)sql",
                iso("l.reviews_polled_at"), iso("l.reviews_full_synced_at"), iso("l.last_sync_error_at")));

    const auto week_ago = to_timestamptz(now - std::chrono::hours(24 * 7));
    const auto counts = tx.exec(
                              "SELECT count(*) FILTER (WHERE status = 'queued'), count(*) FILTER (WHERE status = 'running'), "
                              "count(*) FILTER (WHERE status = 'failed' AND finished_at > $1::timestamptz) FROM jobs",
                              pqxx::params{week_ago})
                            .one_row();
    status.jobs.queued = counts[0].as<std::int64_t>();
    status.jobs.running = counts[1].as<std::int64_t>();
    status.jobs.failed = counts[2].as<std::int64_t>();
    status.jobs.failures = db::rows_as<model::JobFailure>(
        tx,
        std::format("SELECT id, kind, attempts, left(last_error, 500) AS last_error, {} AS failed_at FROM jobs "
                    "WHERE status = 'failed' AND finished_at > $1::timestamptz ORDER BY finished_at DESC, id DESC LIMIT 20",
                    iso("finished_at")),
        pqxx::params{week_ago});
    return status;
}

}  // namespace poni::repo
