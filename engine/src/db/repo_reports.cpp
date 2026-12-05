#include "db/repo_reports.hpp"

#include "core/etag.hpp"
#include "db/database.hpp"
#include "db/repo_knowledge.hpp"
#include "db/repo_settings.hpp"
#include "domain/dates.hpp"
#include "domain/posting_schedule.hpp"
#include "domain/report_html.hpp"
#include "jobs/queue.hpp"

#include <boost/json/parse.hpp>
#include <boost/json/serialize.hpp>
#include <boost/json/value_from.hpp>
#include <boost/json/value_to.hpp>

#include <algorithm>
#include <chrono>
#include <format>
#include <set>
#include <utility>
#include <vector>

namespace poni::repo {

using db::iso;
using db::to_timestamptz;

namespace {

using OptString = std::optional<std::string>;
using OptId = std::optional<std::int64_t>;

// The refusal of an engine that has no bucket, `so` saying what that stops.
std::unexpected<Failure> no_public_bucket(std::string_view so) {
    return conflict("no_public_bucket", std::format("No public bucket is configured (PONI_PUBLIC_BUCKET), so {}.", so));
}

constexpr int kMaxPeriodDays = 400;

core::TimePoint from_micros(std::int64_t micros) { return core::TimePoint(std::chrono::microseconds(micros)); }

std::vector<std::string> typed_list(const pqxx::field_ref& field) {
    return boost::json::value_to<std::vector<std::string>>(boost::json::parse(field.as<std::string>()));
}

std::string micros(std::string_view column) { return std::format("(extract(epoch FROM {}) * 1000000)::bigint", column); }

// `base` is the placeholder of the public bucket's address ("$2"): a bound parameter, never part of the SQL.
std::string report_select(std::string_view base) {
    return std::format(R"sql(
        SELECT p.id, p.location_id, l.title AS location_title, p.period_start::text AS period_start, p.period_end::text AS period_end,
               p.time_zone, p.format, p.sections, p.schedule_id, (SELECT u.email FROM users u WHERE u.id = p.requested_by) AS requested_by, p.status, p.error,
               CASE WHEN p.status = 'ready' AND {0}::text <> '' THEN {0} || p.page_object END AS url,
               CASE WHEN p.status IN ('discarded', 'expired') AND {0} <> '' AND p.archive_object IS NOT NULL
                    THEN {0} || p.archive_object END AS archive_url,
               p.auto_send_status,
               (SELECT {2} FROM notification_deliveries d WHERE d.report_id = p.id AND d.status = 'sent' ORDER BY d.sent_at DESC LIMIT 1)
                   AS last_sent_at,
               (p.data->'reviews'->>'new_reviews')::bigint AS new_reviews,
               (p.data->'reviews'->>'average_rating')::float8 AS average_rating,
               (p.data->'reviews'->>'response_rate')::float8 AS response_rate, p.data->>'summary' AS summary,
               nullif(p.data->>'summary_note', '') AS summary_note, {1} AS created_at
          FROM reports p
          JOIN locations l ON l.id = p.location_id)sql",
                       base, iso("p.created_at"), iso("d.sent_at"));
}

boost::json::value report_json(const model::Report& report) {
    return {{"location_id", report.location_id},
            {"period_start", report.period_start},
            {"period_end", report.period_end},
            {"time_zone", report.time_zone},
            {"format", report.format},
            {"sections", boost::json::value_from(report.sections)},
            {"status", report.status}};
}

// ---- schedules ----

std::string schedule_select() {
    return std::format("SELECT s.id, s.location_id, l.title AS location_title, s.frequency, s.weekday, s.month_day, "
                       "to_char(s.time_of_day, 'HH24:MI') AS \"time\", "
                       "s.enabled, s.auto_send, s.recipients, s.sections, s.last_run_on::text AS last_run_on, {} AS created_at, "
                       "{} AS updated_at FROM report_schedules s JOIN locations l ON l.id = s.location_id",
                       iso("s.created_at"), iso("s.updated_at"));
}

// The schedule as the rules read it, in the location's zone, or what is wrong with what was asked for. `input` is
// left as it is stored: the day its frequency does not use is null, and the recipients are cleaned.
Result<domain::ReportSchedule> checked(ScheduleInput& input, const std::string& zone) {
    const auto minute = domain::parse_clock_time(input.time);
    if (!minute) return invalid("\"time\" must be a time of day, HH:MM.");
    if (input.frequency != domain::kWeekly) input.weekday.reset();
    if (input.frequency != domain::kMonthly) input.month_day.reset();
    // A day that fits no int becomes 0, which domain::schedule_problem refuses in its own words: every range and its
    // message stay there, and no value is narrowed into one that passes.
    const auto day = [](std::optional<std::int64_t> value) { return value && std::in_range<int>(*value) ? static_cast<int>(*value) : 0; };
    domain::ReportSchedule out{.frequency = input.frequency,
                               .weekday = day(input.weekday),
                               .month_day = day(input.month_day),
                               .minute_of_day = *minute,
                               .time_zone = zone};
    if (auto problem = domain::schedule_problem(out)) return invalid(std::move(*problem) + ".");
    auto recipients = clean_recipients(input.recipients, 0);
    if (!recipients) return invalid("\"recipients\" must be at most 20 valid email addresses.");
    input.recipients = std::move(*recipients);
    if (input.enabled && input.recipients.empty()) return invalid("A schedule that is on needs at least one recipient.");
    if (input.sections) {
        if (auto problem = domain::report_sections_problem(*input.sections)) return invalid(std::move(*problem));
    }
    return out;
}

boost::json::value schedule_json(const model::ReportSchedule& schedule) {
    auto json = boost::json::value_from(schedule).as_object();
    for (const auto key : {"id", "location_title", "created_at", "updated_at", "last_run_on"}) json.erase(key);
    return json;
}

// The schedule's columns a person sets, from $2 on ($1 is the row's id or its location), in ScheduleInput's order.
pqxx::params schedule_params(std::int64_t first, const ScheduleInput& input, int minute_of_day) {
    return pqxx::params{first,
                        input.frequency,
                        input.weekday,
                        input.month_day,
                        minute_of_day,
                        input.enabled,
                        input.auto_send,
                        db::json_list(input.recipients),
                        input.sections ? std::optional<std::string>(db::json_list(*input.sections)) : std::nullopt};
}

// `$9` of schedule_params as the column it is stored as: null stays null.
std::string sections_array() { return std::format("CASE WHEN $9::jsonb IS NOT NULL THEN {} END", db::text_array("$9")); }

}  // namespace

// ---- creating and building ---------------------------------------------------------

Result<model::Report> create_report(pqxx::transaction_base& tx, audit::Writer& audit, const NewReport& report, std::string_view link_base) {
    const auto location = tx.exec("SELECT enabled, time_zone FROM locations WHERE id = $1", pqxx::params{report.location_id});
    if (location.empty()) return not_found("location");
    if (!location[0][0].as<bool>()) return invalid("The location is switched off, so it gets no report.");
    const auto time_zone = location[0][1].as<std::string>();
    if (!domain::known_time_zone(time_zone)) return invalid(std::format("Unknown time zone '{}'.", time_zone));
    if (report.period.start > report.period.end) return invalid("The period ends before it starts.");
    if ((report.period.end - report.period.start).count() >= kMaxPeriodDays) {
        return invalid(std::format("A report covers at most {} days.", kMaxPeriodDays));
    }
    const auto bounds = domain::period_bounds(report.period, time_zone);
    if (!bounds) return invalid(bounds.error());
    if (bounds->to > audit.now()) return invalid("The period is not over yet: its last day must be before today.");
    if (link_base.empty()) {
        return no_public_bucket("a report's page has nowhere to go");
    }
    // What the report is built as is fixed now, and a later save of the settings changes nothing about it (D-085).
    auto settings = report_settings(tx, report.location_id);
    if (!settings) return std::unexpected(settings.error());
    const auto& sections = report.sections ? *report.sections : settings->sections;

    const auto now = audit.now();
    const auto id = tx.query_value<std::int64_t>(
        std::format("INSERT INTO reports (location_id, period_start, period_end, time_zone, schedule_id, requested_by, auto_send_status, "
                    "status, format, sections, created_at, updated_at) VALUES ($1, $2::date, $3::date, $4, $5, $6, $7, 'building', $8, "
                    "{}, $10::timestamptz, $10::timestamptz) RETURNING id",
                    db::text_array("$9")),
        pqxx::params{report.location_id, domain::format_day(report.period.start), domain::format_day(report.period.end), time_zone,
                     report.schedule_id, audit.person_id(), report.auto_send ? "pending" : "off", settings->format,
                     db::json_list(sections), to_timestamptz(now)});
    jobs::sql::enqueue(tx,
                       {.kind = std::string(kBuildReportKind),
                        .payload = boost::json::object{{"report_id", id}},
                        .run_at = std::nullopt,
                        .idempotency_key = std::format("report:{}", id),
                        .max_attempts = kBuildReportAttempts},
                       now);
    auto created = *get_report(tx, id, link_base);
    auto after = report_json(created).as_object();
    if (report.schedule_id) after["schedule_id"] = *report.schedule_id;
    audit.record("report.create", "report", id, {.after = std::move(after)});
    return created;
}

std::optional<ReportWork> load_report_work(pqxx::transaction_base& tx, std::int64_t report_id, core::TimePoint now) {
    const auto rows = tx.exec("SELECT p.location_id, l.title, l.industry_key, p.period_start::text, p.period_end::text, p.time_zone, "
                              "l.enabled, l.google_location_id, l.access_status = 'active', array_to_json(p.sections)::text "
                              "FROM reports p JOIN locations l ON l.id = p.location_id WHERE p.id = $1 AND p.status = 'building'",
                              pqxx::params{report_id});
    if (rows.empty()) return std::nullopt;
    const auto row = rows[0];
    if (!row[6].as<bool>()) {
        fail_report(tx, report_id, "The location was switched off before its report was built.", now);
        return std::nullopt;
    }
    ReportWork work;
    work.report_id = report_id;
    work.location = {.id = row[0].as<std::int64_t>(), .google_location_id = row[7].as<std::string>(), .accessible = row[8].as<bool>()};
    auto& input = work.input;
    input.location_id = work.location.id;
    input.location_title = row[1].as<std::string>();
    input.period = {domain::parse_report_day(row[3].as<std::string>()).value(), domain::parse_report_day(row[4].as<std::string>()).value()};
    input.time_zone = row[5].as<std::string>();
    input.sections = typed_list(row[9]);
    input.generated_at = std::format("{:%FT%T}Z", std::chrono::floor<std::chrono::seconds>(now));

    // create_report accepted the zone; if the system's database has lost it since, the job fails with that message.
    const auto bounds = domain::period_bounds(input.period, input.time_zone);
    const auto before = domain::period_bounds(domain::previous_period(input.period), input.time_zone);
    if (!bounds || !before) throw std::runtime_error(bounds ? before.error() : bounds.error());
    const auto from = to_timestamptz(bounds->from), to = to_timestamptz(bounds->to), earlier = to_timestamptz(before->from);

    if (const auto industry = row[2].as<OptString>()) {
        if (const auto rules = industry_rules(tx, *industry)) {
            for (const auto& topic : rules->topics) input.topic_labels[topic.id] = topic.label;
            for (const auto& type : rules->item_types) {
                if (type.is_person()) input.person_item_types.insert(type.id);
            }
        }
    }

    // Every review up to the end of the period counts for the overall rating; removed ones for nothing.
    const auto running = tx.exec("SELECT count(*), coalesce(sum(rating), 0) FROM reviews WHERE location_id = $1 AND removed_at IS NULL "
                                 "AND rating IS NOT NULL AND google_created_at < $2::timestamptz",
                                 pqxx::params{input.location_id, to})
                             .one_row();
    input.running_count = running[0].as<std::int64_t>();
    input.running_rating_sum = running[1].as<std::int64_t>();

    const auto reviews = tx.exec(std::format(R"sql(
        SELECT coalesce(r.rating, 0), ((r.google_created_at AT TIME ZONE $4)::date)::text, {},
               coalesce(r.original_text, r.comment, ''), coalesce(r.reviewer_name, ''), r.reviewer_photo_url,
               CASE WHEN r.reply_text IS NOT NULL THEN {} END, coalesce(a.sentiment, ''), coalesce(a.topics::text, '[]'),
               coalesce(a.items::text, '[]'), r.google_created_at >= $3::timestamptz
          FROM reviews r
          LEFT JOIN LATERAL (SELECT x.sentiment, x.topics, x.items FROM review_analyses x
                              WHERE x.review_id = r.id AND x.status = 'ok' ORDER BY x.id DESC LIMIT 1) a ON true
         WHERE r.location_id = $1 AND r.removed_at IS NULL
           AND r.google_created_at >= $2::timestamptz AND r.google_created_at < $5::timestamptz
         ORDER BY r.google_created_at, r.id)sql",
                                             micros("r.google_created_at"), micros("r.google_reply_updated_at")),
                                 pqxx::params{input.location_id, earlier, from, input.time_zone, to});
    for (const auto& r : reviews) {
        domain::ReportReview review;
        review.rating = r[0].as<int>();
        review.day = domain::parse_report_day(r[1].as<std::string>()).value();
        review.created = from_micros(r[2].as<std::int64_t>());
        review.text = r[3].as<std::string>();
        review.reviewer_name = r[4].as<std::string>();
        review.reviewer_photo_url = r[5].as<OptString>();
        if (const auto replied = r[6].as<OptId>()) review.replied_at = from_micros(*replied);
        review.sentiment = r[7].as<std::string>();
        review.topics = boost::json::value_to<std::vector<domain::TopicMention>>(boost::json::parse(r[8].as<std::string>()));
        review.items = boost::json::value_to<std::vector<domain::ItemMention>>(boost::json::parse(r[9].as<std::string>()));
        (r[10].as<bool>() ? input.reviews : input.previous_reviews).push_back(std::move(review));
    }

    // The serious issues are a line of the reviews section: without it they are not counted, and both stay 0.
    if (domain::has_section(input.sections, "reviews")) {
        const auto escalations = tx.exec(
            "SELECT count(*) FILTER (WHERE e.opened_at >= $2::timestamptz AND e.opened_at < $3::timestamptz), "
            "count(*) FILTER (WHERE e.closed_at >= $2::timestamptz AND e.closed_at < $3::timestamptz) "
            "FROM escalations e JOIN reviews r ON r.id = e.review_id WHERE r.location_id = $1",
            pqxx::params{input.location_id, from, to}).one_row();
        input.escalations_opened = escalations[0].as<std::int64_t>();
        input.escalations_closed = escalations[1].as<std::int64_t>();
    }
    return work;
}

std::optional<std::string> name_report_page(pqxx::transaction_base& tx, std::int64_t report_id, const std::string& candidate) {
    const auto rows = tx.exec("UPDATE reports SET page_object = coalesce(page_object, $2) WHERE id = $1 AND status = 'building' "
                              "RETURNING page_object",
                              pqxx::params{report_id, candidate});
    if (rows.empty()) return std::nullopt;
    return rows[0][0].as<std::string>();
}

std::optional<ReportMail> store_built_report(pqxx::transaction_base& tx, std::int64_t report_id, const domain::ReportData& data,
                                             std::string_view link_base, core::TimePoint now) {
    const auto rows = tx.exec("UPDATE reports SET status = 'ready', data = $2::jsonb, error = NULL, built_at = $3::timestamptz, "
                              "updated_at = $3::timestamptz WHERE id = $1 AND status = 'building' RETURNING auto_send_status",
                              pqxx::params{report_id, boost::json::serialize(boost::json::value_from(data)), to_timestamptz(now)});
    if (rows.empty() || rows[0][0].as<std::string>() != "pending") return std::nullopt;
    // Checked here, so that `done` is written before any email and in the one run that made the report ready:
    // a schedule's send happens at most once, and nothing is checked again between `done` and the send.
    // To its own schedule's recipients, as that schedule holds them now, and only while it is still on and still
    // sends by itself: a person who switched either off while the report built is obeyed (D-111).
    auto mail = prepare_report_send(tx, report_id, std::nullopt, link_base, SendFor::schedule);
    if (!mail) return std::nullopt;  // pending: a person can send it to the location's schedules' recipients; nothing records why the schedule did not
    tx.exec("UPDATE reports SET auto_send_status = 'done' WHERE id = $1", pqxx::params{report_id}).no_rows();
    return std::move(*mail);
}

void fail_report(pqxx::transaction_base& tx, std::int64_t report_id, const std::string& error, core::TimePoint now) {
    tx.exec("UPDATE reports SET status = 'failed', error = $2, updated_at = $3::timestamptz WHERE id = $1 AND status = 'building'",
            pqxx::params{report_id, error, to_timestamptz(now)});
}

// ---- sending -------------------------------------------------------------------------

namespace {

// The addresses the query gives, sorted here, by bytes (the database's collation would not sort the punctuation
// of an address the same everywhere), each once.
std::vector<std::string> sorted_addresses(pqxx::transaction_base& tx, pqxx::zview query, const pqxx::params& params) {
    std::vector<std::string> out;
    for (const auto& row : tx.exec(query, params)) out.push_back(row[0].as<std::string>());
    std::ranges::sort(out);
    const auto repeats = std::ranges::unique(out);
    out.erase(repeats.begin(), repeats.end());
    return out;
}

// The recipients of the schedule that made the report, read with its switches as they are now: a schedule that is
// off, or no longer sends by itself, gives nobody. The schedule must be of the report's own location as well as
// the report's: if the two ever diverged, the send finds nobody rather than another location's list.
std::vector<std::string> schedule_recipients(pqxx::transaction_base& tx, std::int64_t report_id) {
    return sorted_addresses(tx,
                            "SELECT a.address FROM reports p "
                            "JOIN report_schedules s ON s.id = p.schedule_id AND s.location_id = p.location_id AND s.enabled AND s.auto_send, "
                            "unnest(s.recipients) a(address) WHERE p.id = $1",
                            pqxx::params{report_id});
}

}  // namespace

std::vector<std::string> report_recipients(pqxx::transaction_base& tx, std::int64_t location_id) {
    return sorted_addresses(tx, "SELECT a.address FROM report_schedules s, unnest(s.recipients) a(address) WHERE s.location_id = $1",
                            pqxx::params{location_id});
}

Result<ReportMail> prepare_report_send(pqxx::transaction_base& tx, std::int64_t report_id,
                                       const std::optional<std::vector<std::string>>& only, std::string_view link_base, SendFor who) {
    if (only && only->empty()) return invalid("\"recipients\" must name at least one address; leave it out to send to all.");
    const auto rows = tx.exec("SELECT p.status, p.location_id, l.enabled, p.page_object, p.data::text "
                              "FROM reports p JOIN locations l ON l.id = p.location_id WHERE p.id = $1 FOR UPDATE OF p",
                              pqxx::params{report_id});
    if (rows.empty()) return not_found("report");
    const auto row = rows[0];
    if (row[0].as<std::string>() != "ready") return conflict("report_not_ready", "Only a report that is ready can be sent.");
    const auto location_id = row[1].as<std::int64_t>();
    if (!row[2].as<bool>()) return conflict("location_not_enabled", "The location is switched off, so its reports are not sent.");
    if (!tx.query_value<bool>("SELECT email_sending_enabled FROM system_settings")) {
        return conflict("sending_off", "Email sending is switched off, so the report would reach nobody. Switch it on first.");
    }
    // What the Gmail channel needs before it sends (http::stored_mailbox_address). Whether its token still works shows
    // as each address's failure.
    if (!tx.query_value<bool>("SELECT EXISTS (SELECT 1 FROM credentials WHERE name = $1 AND account_email IS NOT NULL)",
                              pqxx::params{kGmailCredential})) {
        return conflict("sending_off", "No sending mailbox is connected, so the report would reach nobody. Connect it on the status page first.");
    }
    if (link_base.empty()) {
        return no_public_bucket("the report has no page to link to");
    }
    const bool by_person = who == SendFor::person;
    auto recipients = by_person ? report_recipients(tx, location_id) : schedule_recipients(tx, report_id);
    if (recipients.empty()) {
        return conflict("no_recipients", by_person ? "This location's report schedules name no recipient. Add one to a schedule first."
                                                   : "The schedule that made this report names no recipient or no longer sends by itself.");
    }
    if (only) {
        std::vector<std::string> wanted;
        for (const auto& raw : *only) {
            auto address = normal_address(raw);
            if (!std::ranges::binary_search(recipients, address)) {
                return invalid(std::format("\"{}\" is not a recipient of this location's report schedules.", address));
            }
            wanted.push_back(std::move(address));
        }
        // What is left stays sorted and holds each address once, however often it was asked for.
        std::erase_if(recipients, [&wanted](const std::string& address) { return !std::ranges::contains(wanted, address); });
    }
    const auto data = boost::json::value_to<domain::ReportData>(boost::json::parse(row[4].as<std::string>()));
    return ReportMail{.location_id = location_id,
                      .recipients = std::move(recipients),
                      .subject = std::format("Your Google reviews and visibility report, {}", domain::period_label(data.period_start, data.period_end)),
                      .body = domain::render_report_email(data, std::string(link_base) + row[3].as<std::string>())};
}

Result<model::Report> record_report_send(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t report_id, const ReportMail& mail,
                                         const std::vector<ReportDelivery>& outcomes, std::string_view event_key,
                                         std::string_view link_base) {
    record_report_deliveries(tx, report_id, mail.location_id, audit.person_id(), event_key, mail.subject, mail.body, outcomes, audit.now());
    const auto tried = static_cast<std::int64_t>(outcomes.size());
    const auto sent = static_cast<std::int64_t>(std::ranges::count_if(outcomes, &ReportDelivery::sent));
    // Counts only: the addresses are in the delivery rows.
    audit.record("report.send", "report", report_id,
                 {.after = boost::json::object{{"recipients", tried}, {"sent", sent}, {"failed", tried - sent}}});
    return *get_report(tx, report_id, link_base);
}

// ---- discarding ----------------------------------------------------------------------

Result<std::optional<DiscardWork>> begin_discard(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t report_id,
                                                 std::string_view archive_token, std::string_view link_base) {
    const auto rows = tx.exec("SELECT status, page_object, archive_object FROM reports WHERE id = $1 FOR UPDATE", pqxx::params{report_id});
    if (rows.empty()) return not_found("report");
    const auto status = rows[0][0].as<std::string>();
    const auto page = rows[0][1].as<OptString>();

    if (status == "ready" || status == "failed") {
        const auto before = *get_report(tx, report_id, link_base);
        std::optional<DiscardWork> work;
        if (!page) {
            // Nothing was ever put into the bucket for it (D-104 point 11): there is nothing to move.
            tx.exec("UPDATE reports SET status = 'discarded', updated_at = $2::timestamptz WHERE id = $1",
                    pqxx::params{report_id, to_timestamptz(audit.now())});
        } else {
            if (link_base.empty()) return no_public_bucket("the report's page cannot be moved");
            // Named before anything is copied, and never cleared or replaced afterwards: every object a discard writes is
            // named by its row for good. The extension is the page's.
            const auto dot = page->rfind('.');
            const auto archive = std::format("a/{}{}", archive_token, dot == std::string::npos ? std::string{} : page->substr(dot));
            const auto named = tx.exec("UPDATE reports SET status = 'discarding', archive_object = coalesce(archive_object, $2), "
                                       "updated_at = $3::timestamptz WHERE id = $1 RETURNING archive_object",
                                       pqxx::params{report_id, archive, to_timestamptz(audit.now())})
                                   .one_row();
            work = DiscardWork{.page_object = *page, .archive_object = named[0].as<std::string>()};
        }
        // Written when the discard begins: one that breaks off after this step still has its entry, in the name of the
        // person who began it. No object's name or address is in it.
        audit.record("report.discard", "report", report_id,
                     {.before = report_json(before), .after = report_json(*get_report(tx, report_id, link_base))});
        return work;
    }
    if (status == "discarding") {
        if (link_base.empty()) return no_public_bucket("the report's page cannot be moved");
        audit.nothing_changed();  // the entry was written when it began
        return DiscardWork{.page_object = page.value(), .archive_object = rows[0][2].as<std::string>()};
    }
    if (status == "building") return conflict("report_not_ready", "A report that is still being built cannot be discarded.");
    // "discarded", "expired", and any status the engine does not write: never taken for one that may be finished.
    return conflict("report_discarded", "The report is discarded already.");
}

void finish_discard(pqxx::transaction_base& tx, std::int64_t report_id, core::TimePoint now) {
    tx.exec("UPDATE reports SET status = 'discarded', updated_at = $2::timestamptz WHERE id = $1 AND status = 'discarding'",
            pqxx::params{report_id, to_timestamptz(now)});
}

// ---- reading -------------------------------------------------------------------------

model::ReportList list_reports(pqxx::transaction_base& tx, const ReportFilter& filter, std::string_view link_base) {
    db::Conditions where;
    const auto base = where.bind(std::string(link_base));
    if (filter.location_id) where.add("p.location_id = " + where.bind(*filter.location_id));
    if (!filter.status.empty()) where.add("p.status = " + where.bind(filter.status));
    // One key, in either direction; the id breaks ties, so that paging is stable both ways.
    const std::string_view direction = filter.descending ? "DESC" : "ASC";
    return db::page<model::Report>(tx, report_select(base), std::move(where), std::format("p.created_at {0}, p.id {0}", direction), filter.page,
                                   db::FilledLater{"recipients", "deliveries"});
}

std::optional<model::Report> get_report(pqxx::transaction_base& tx, std::int64_t id, std::string_view link_base) {
    auto report = db::row_as<model::Report>(tx, report_select("$2") + " WHERE p.id = $1", pqxx::params{id, std::string(link_base)},
                                            db::FilledLater{"recipients", "deliveries"});
    if (!report) return report;
    report->recipients = report_recipients(tx, report->location_id);
    report->deliveries = report_deliveries(tx, id);
    return report;
}

// ---- report settings and schedules ----------------------------------------------------

namespace {

std::vector<model::ReportSchedule> schedules_of(pqxx::transaction_base& tx, std::int64_t location_id) {
    return db::rows_as<model::ReportSchedule>(tx, schedule_select() + " WHERE s.location_id = $1 ORDER BY s.id", pqxx::params{location_id});
}

model::ReportSchedule schedule_by_id(pqxx::transaction_base& tx, std::int64_t id) {
    return db::one_as<model::ReportSchedule>(tx, schedule_select() + " WHERE s.id = $1", pqxx::params{id});
}

// The order a save takes its locks in, which current_report_settings_etag takes too: the report_settings row, then
// the schedules in id order, as the scheduler's tick locks them. Not the location's row: the tick holds schedules and
// then needs FOR KEY SHARE on the location for what it inserts, so FOR UPDATE there would deadlock with it (D-111).
bool lock_report_settings(pqxx::transaction_base& tx, std::int64_t location_id) {
    if (tx.exec("SELECT 1 FROM report_settings WHERE location_id = $1 FOR UPDATE", pqxx::params{location_id}).empty()) return false;
    tx.exec("SELECT id FROM report_schedules WHERE location_id = $1 ORDER BY id FOR UPDATE", pqxx::params{location_id});
    return true;
}

ScheduleInput input_of(const model::ReportSchedule& schedule) {
    return {.id = schedule.id,
            .frequency = schedule.frequency,
            .weekday = schedule.weekday,
            .month_day = schedule.month_day,
            .time = schedule.time,
            .enabled = schedule.enabled,
            .auto_send = schedule.auto_send,
            .recipients = schedule.recipients,
            .sections = schedule.sections};
}

void insert_schedule(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id, const ScheduleInput& wanted, int minute_of_day) {
    auto params = schedule_params(location_id, wanted, minute_of_day);
    params.append(to_timestamptz(audit.now()));
    const auto id = tx.query_value<std::int64_t>(
        std::format("INSERT INTO report_schedules (location_id, frequency, weekday, month_day, time_of_day, enabled, auto_send, recipients, "
                    "sections, created_at, updated_at) VALUES ($1, $2, $3, $4, make_time($5::int / 60, $5::int % 60, 0), $6, $7, {}, {}, $10::timestamptz, $10::timestamptz) RETURNING id",
                    db::text_array("$8"), sections_array()),
        params);
    audit.record("report_schedule.create", "report_schedule", id, {.after = schedule_json(schedule_by_id(tx, id))});
}

// A schedule whose own members did not change is not written: it keeps its updated_at.
void update_schedule(pqxx::transaction_base& tx, audit::Writer& audit, const model::ReportSchedule& before, const ScheduleInput& wanted,
                     int minute_of_day) {
    auto after = before;
    after.frequency = wanted.frequency;
    after.weekday = wanted.weekday;
    after.month_day = wanted.month_day;
    after.time = wanted.time;
    after.enabled = wanted.enabled;
    after.auto_send = wanted.auto_send;
    after.recipients = wanted.recipients;
    after.sections = wanted.sections;
    if (schedule_json(after) == schedule_json(before)) return;
    // A new updated_at also means: no run for a moment that passed before this change. last_run_on stays the engine's.
    auto params = schedule_params(before.id, wanted, minute_of_day);
    params.append(to_timestamptz(audit.now()));
    tx.exec(std::format("UPDATE report_schedules SET frequency = $2, weekday = $3, month_day = $4, "
                        "time_of_day = make_time($5::int / 60, $5::int % 60, 0), enabled = $6, "
                        "auto_send = $7, recipients = {}, sections = {}, updated_at = $10::timestamptz WHERE id = $1",
                        db::text_array("$8"), sections_array()),
            params)
        .no_rows();
    audit.record("report_schedule.update", "report_schedule", before.id,
                 {.before = schedule_json(before), .after = schedule_json(schedule_by_id(tx, before.id))});
}

// Its reports stay; they only forget which schedule asked for them.
void delete_schedule(pqxx::transaction_base& tx, audit::Writer& audit, const model::ReportSchedule& before) {
    tx.exec("DELETE FROM report_schedules WHERE id = $1", pqxx::params{before.id});
    audit.record("report_schedule.delete", "report_schedule", before.id,
                 {.before = schedule_json(before), .location_id = before.location_id});  // the row is gone
}

}  // namespace

Result<model::ReportSettings> served_report_settings(pqxx::transaction_base& tx, std::int64_t location_id) {
    auto bundle = report_settings(tx, location_id);
    if (!bundle) return std::unexpected(bundle.error());
    return model::ReportSettings{
        .format = std::move(bundle->format), .sections = std::move(bundle->sections), .schedules = schedules_of(tx, location_id)};
}

boost::json::object editable(const model::ReportSettings& settings) {
    boost::json::array schedules;
    for (const auto& schedule : settings.schedules) schedules.push_back(boost::json::value_from(input_of(schedule)));
    boost::json::object out;
    out["format"] = settings.format;
    out["sections"] = boost::json::value_from(settings.sections);
    out["schedules"] = std::move(schedules);
    return out;
}

Result<std::string> current_report_settings_etag(pqxx::transaction_base& tx, std::int64_t location_id) {
    if (!lock_report_settings(tx, location_id)) return not_found("location");
    const auto stored = served_report_settings(tx, location_id);
    if (!stored) return std::unexpected(stored.error());
    return core::etag(editable(*stored));
}

Result<model::ReportSettings> replace_report_settings(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t location_id,
                                                      const ReportSettingsInput& input) {
    if (!lock_report_settings(tx, location_id)) return not_found("location");
    const auto location = tx.exec("SELECT enabled, time_zone FROM locations WHERE id = $1", pqxx::params{location_id});
    const bool switched_on = location[0][0].as<bool>();
    const auto zone = location[0][1].as<std::string>();
    const domain::ReportSettings bundle{.format = input.format, .sections = input.sections};
    if (auto problem = domain::check_report_settings(bundle)) return invalid(std::move(*problem));

    // Everything is checked before anything is written: a refusal after an entry was recorded would be committed.
    const auto stored = schedules_of(tx, location_id);
    auto wanted = input.schedules;
    std::vector<int> minutes;
    std::set<std::int64_t> named;
    for (auto& schedule : wanted) {
        if (schedule.id) {
            if (!std::ranges::contains(stored, *schedule.id, &model::ReportSchedule::id)) {
                return invalid(std::format("Schedule {} is not one of this location's schedules.", *schedule.id));
            }
            if (!named.insert(*schedule.id).second) return invalid(std::format("Schedule {} is sent more than once.", *schedule.id));
        } else if (!switched_on) {
            return invalid("The location is switched off, so it gets no report.");
        }
        const auto rules = checked(schedule, zone);
        if (!rules) return std::unexpected(rules.error());
        minutes.push_back(rules->minute_of_day);
    }

    // In place, in id order: what was left out goes, what was named is updated, and the new ones come last.
    for (const auto& before : stored) {
        const auto sent = std::ranges::find(wanted, std::optional(before.id), &ScheduleInput::id);
        if (sent == wanted.end()) {
            delete_schedule(tx, audit, before);
        } else {
            update_schedule(tx, audit, before, *sent, minutes[static_cast<std::size_t>(sent - wanted.begin())]);
        }
    }
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        if (!wanted[i].id) insert_schedule(tx, audit, location_id, wanted[i], minutes[i]);
    }
    // Records nothing_changed when the bundle is as stored, which a save of unchanged schedules needs too.
    const auto written = write_report_bundle(tx, audit, location_id, bundle);
    if (!written) return std::unexpected(written.error());
    return served_report_settings(tx, location_id);
}

int fail_stalled_reports(pqxx::transaction_base& tx, core::TimePoint now) {
    return static_cast<int>(
        tx.exec("UPDATE reports SET status = 'failed', error = 'The job that builds this report did not finish.', "
                "updated_at = $1::timestamptz WHERE status = 'building' AND created_at < $2::timestamptz "
                "AND NOT EXISTS (SELECT 1 FROM jobs j WHERE j.kind = $3 AND j.status IN ('queued', 'running') "
                "                 AND (j.payload->>'report_id')::bigint = reports.id) RETURNING id",
                pqxx::params{to_timestamptz(now), to_timestamptz(now - kReportStalledAfter), std::string(kBuildReportKind)})
            .size());
}

int start_due_reports(pqxx::transaction_base& tx, std::string_view link_base, core::TimePoint now) {
    int started = 0;
    const auto rows = tx.exec(std::format(
        "SELECT s.id, s.location_id, s.frequency, coalesce(s.weekday, 0), coalesce(s.month_day, 0), "
        "(date_part('hour', s.time_of_day) * 60 + date_part('minute', s.time_of_day))::int, l.time_zone, "
        "s.auto_send, s.last_run_on::text, {}, array_to_json(s.sections)::text FROM report_schedules s JOIN locations l ON l.id = s.location_id "
        "WHERE s.enabled AND l.enabled ORDER BY s.id FOR UPDATE OF s",
        micros("s.updated_at")));
    for (const auto& row : rows) {
        const domain::ReportSchedule schedule{.frequency = row[2].as<std::string>(),
                                              .weekday = row[3].as<int>(),
                                              .month_day = row[4].as<int>(),
                                              .minute_of_day = row[5].as<int>(),
                                              .time_zone = row[6].as<std::string>()};
        const auto run = domain::last_occurrence(schedule, now);
        if (!run) continue;  // a zone the system no longer knows: nothing runs
        if (run->at <= from_micros(row[9].as<std::int64_t>())) continue;
        const auto last = row[8].as<OptString>();
        if (last && domain::parse_report_day(*last).value() >= run->local_day) continue;

        const auto id = row[0].as<std::int64_t>();
        tx.exec("UPDATE report_schedules SET last_run_on = $2::date WHERE id = $1", pqxx::params{id, domain::format_day(run->local_day)});
        audit::Writer audit{tx, audit::Actor::system("report-schedule"), now};
        const auto created = create_report(tx, audit,
                                           {.location_id = row[1].as<std::int64_t>(),
                                            .period = domain::period_for(schedule.frequency, run->local_day),
                                            .schedule_id = id,
                                            .auto_send = row[7].as<bool>(),
                                            .sections = row[10].is_null() ? std::nullopt : std::optional(typed_list(row[10]))},
                                           link_base);
        if (created) ++started;
    }
    return started;
}

}  // namespace poni::repo
