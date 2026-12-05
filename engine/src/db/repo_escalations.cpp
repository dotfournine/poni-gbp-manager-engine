#include "db/repo_escalations.hpp"

#include "core/text.hpp"
#include "db/database.hpp"
#include "db/repo_reviews.hpp"


#include <algorithm>
#include <array>
#include <format>
#include <map>

namespace poni::repo {

using db::iso;
using db::to_timestamptz;

namespace {

using OptId = std::optional<std::int64_t>;

constexpr std::array<std::string_view, 5> kCloseReasons{"resolved", "review_removed", "review_updated", "no_response", "dropped"};

// A case's row does not hold its review: with_reviews adds it.
const db::FilledLater kReview{"review"};

std::string case_select() {
    return std::format(R"sql(
        SELECT e.id, e.review_id, e.status,
               coalesce((SELECT x.severity_flags FROM review_analyses x WHERE x.id = e.analysis_id), '[]') AS severity_flags,
               CASE WHEN a.id IS NOT NULL
                    THEN jsonb_build_object('id', a.id, 'email', a.email, 'name', a.name, 'picture_url', a.picture_url, 'status', a.status, 'role', a.role) END AS assignee,
               {} AS assigned_at, e.close_reason, e.close_note, (SELECT u.email FROM users u WHERE u.id = e.closed_by) AS closed_by,
               {} AS closed_at, {} AS opened_at, {} AS updated_at
          FROM escalations e
          JOIN reviews r ON r.id = e.review_id
          JOIN locations l ON l.id = r.location_id
          LEFT JOIN users a ON a.id = e.assignee_id)sql",
                       iso("e.assigned_at"), iso("e.closed_at"), iso("e.opened_at"), iso("e.updated_at"));
}

// Gives each escalation its review, the newest analysis and draft included,
// so the page needs one call. The reviews are read together, not one by one.
std::vector<model::Escalation> with_reviews(pqxx::transaction_base& tx, std::vector<model::Escalation> escalations) {
    std::vector<std::int64_t> review_ids;
    for (const auto& escalation : escalations) review_ids.push_back(escalation.review_id);
    std::map<std::int64_t, model::Review> reviews;
    for (auto& review : get_reviews(tx, review_ids)) {
        const auto id = review.id;
        reviews.emplace(id, std::move(review));
    }
    for (auto& escalation : escalations) escalation.review = std::move(reviews.at(escalation.review_id));
    return escalations;
}

boost::json::value optional_json(const OptId& id) { return id ? boost::json::value(*id) : boost::json::value(nullptr); }

}  // namespace

OpenedCase open_case_for_flags(pqxx::transaction_base& tx, std::int64_t review_id, std::int64_t analysis_id,
                               const std::vector<domain::RaisedFlag>& flags, core::TimePoint now) {
    const auto now_text = to_timestamptz(now);
    const auto actor = audit::Actor::system("review-analysis");
    boost::json::array flag_ids;
    for (const auto& flag : flags) flag_ids.emplace_back(flag.id);

    const auto existing = tx.exec("SELECT id, status, analysis_id FROM escalations WHERE review_id = $1 FOR UPDATE", pqxx::params{review_id});
    if (existing.empty()) {
        const auto rows = tx.exec(
            "INSERT INTO escalations (review_id, analysis_id, opened_at, updated_at) "
            "VALUES ($1, $2, $3::timestamptz, $3::timestamptz) "
            "ON CONFLICT (review_id) DO NOTHING RETURNING id",
            pqxx::params{review_id, analysis_id, now_text});
        // No row: another job opened it a moment ago, and alerted.
        if (rows.empty()) return {.id = tx.query_value<std::int64_t>("SELECT id FROM escalations WHERE review_id = $1", pqxx::params{review_id})};
        const auto id = rows[0][0].as<std::int64_t>();
        audit::record(tx, actor,
                      {.action = "escalation.open",
                       .object_type = "escalation",
                       .object_id = std::to_string(id),
                       .after = {{"review_id", review_id}, {"severity_flags", flag_ids}}},
                      now);
        return {.id = id, .alert = true};
    }

    const auto id = existing[0][0].as<std::int64_t>();
    const bool closed = existing[0][1].as<std::string>() == "closed";
    const bool newer_analysis = existing[0][2].as<OptId>() != OptId(analysis_id);
    if (closed && newer_analysis) {
        // The review was analyzed again (it was edited, or staff asked) and is
        // still flagged: the matter is not finished after all.
        tx.exec("UPDATE escalations SET status = 'open', close_reason = NULL, close_note = '', closed_by = NULL, closed_at = NULL, "
                "analysis_id = $2, opened_at = $3::timestamptz, updated_at = $3::timestamptz WHERE id = $1",
                pqxx::params{id, analysis_id, now_text})
            .no_rows();
        audit::record(tx, actor,
                      {.action = "escalation.reopen",
                       .object_type = "escalation",
                       .object_id = std::to_string(id),
                       .after = {{"review_id", review_id}, {"severity_flags", flag_ids}}},
                      now);
        return {.id = id, .alert = true};
    }
    if (!closed && newer_analysis) {
        tx.exec("UPDATE escalations SET analysis_id = $2, updated_at = $3::timestamptz WHERE id = $1",
                pqxx::params{id, analysis_id, now_text})
            .no_rows();
    }
    return {.id = id};
}

model::EscalationList list_escalations(pqxx::transaction_base& tx, const EscalationFilter& filter) {
    db::Conditions where;
    if (!filter.status.empty()) where.add(std::format("e.status = {}", where.bind(filter.status)));
    if (filter.location_id) where.add(std::format("r.location_id = {}", where.bind(*filter.location_id)));
    if (filter.assignee_id) where.add(std::format("e.assignee_id = {}", where.bind(*filter.assignee_id)));
    // One key, in either direction; the id breaks ties, so that paging is stable both ways.
    const std::string_view direction = filter.descending ? "DESC" : "ASC";
    auto page = db::page<model::Escalation>(tx, case_select(), where, std::format("e.opened_at {0}, e.id {0}", direction), filter.page, kReview);
    page.items = with_reviews(tx, std::move(page.items));
    return page;
}

std::optional<model::Escalation> get_escalation(pqxx::transaction_base& tx, std::int64_t id) {
    auto found = db::rows_as<model::Escalation>(tx, case_select() + " WHERE e.id = $1", pqxx::params{id}, kReview);
    if (found.empty()) return std::nullopt;
    return std::move(with_reviews(tx, std::move(found)).front());
}

Result<model::Escalation> assign_escalation(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t id,
                                            std::optional<std::int64_t> assignee_id) {
    const auto rows = tx.exec("SELECT status, assignee_id FROM escalations WHERE id = $1 FOR UPDATE", pqxx::params{id});
    if (rows.empty()) return not_found("escalation");
    if (rows[0][0].as<std::string>() != "open") return conflict("escalation_closed", "The escalation is closed.");
    const auto before = rows[0][1].as<OptId>();
    if (assignee_id) {
        const auto assignee = tx.exec("SELECT status, role_account FROM users WHERE id = $1", pqxx::params{*assignee_id});
        if (assignee.empty() || assignee[0][0].as<std::string>() != "active") {
            return conflict("user_not_found", "There is no such user, or the user is disabled.");
        }
        // A role account is no person (D-106); the staff check marks one from the directory's organizational unit.
        if (assignee[0][1].as<bool>()) return conflict("user_role_account", "The user is a role account, not a person.");
    }
    if (before == assignee_id) {
        audit.nothing_changed();
        return *get_escalation(tx, id);
    }
    tx.exec("UPDATE escalations SET assignee_id = $2, assigned_at = CASE WHEN $2::bigint IS NULL THEN NULL ELSE $3::timestamptz END, "
            "updated_at = $3::timestamptz WHERE id = $1",
            pqxx::params{id, assignee_id, to_timestamptz(audit.now())})
        .no_rows();
    audit.record("escalation.assign", "escalation", id,
                 {.before = {{"assignee_id", optional_json(before)}},
                  .after = {{"assignee_id", optional_json(assignee_id)}}});
    return *get_escalation(tx, id);
}

Result<model::Escalation> close_escalation(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t id, const std::string& reason,
                                           const std::string& note) {
    const auto rows = tx.exec("SELECT status FROM escalations WHERE id = $1 FOR UPDATE", pqxx::params{id});
    if (rows.empty()) return not_found("escalation");
    if (rows[0][0].as<std::string>() != "open") return conflict("escalation_closed", "The escalation is closed.");
    const std::string cleaned_note(text::trim(note));
    if (!std::ranges::contains(kCloseReasons, std::string_view(reason)) || text::length(cleaned_note) > 2000) {
        return invalid("\"reason\" must be resolved, review_removed, review_updated, no_response or dropped, and \"note\" at most 2000 characters.");
    }
    tx.exec("UPDATE escalations SET status = 'closed', close_reason = $2, close_note = $3, closed_by = $4, closed_at = $5::timestamptz, "
            "updated_at = $5::timestamptz WHERE id = $1",
            pqxx::params{id, reason, cleaned_note, audit.user_id(), to_timestamptz(audit.now())})
        .no_rows();
    audit.record("escalation.close", "escalation", id,
                 {.before = {{"status", "open"}},
                  .after = {{"status", "closed"}, {"reason", reason}, {"note", cleaned_note}}});
    return *get_escalation(tx, id);
}

}  // namespace poni::repo
