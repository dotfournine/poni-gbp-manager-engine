// The reports part of the dashboard's API (FR-8, D-085, D-102, D-104, D-111):
// a location's report settings with its report schedules (D-111), the list of
// reports, generating a location's report by hand, reading one, sending one by
// email, discarding one.
//
// Every route here needs a signed-in person. The engine serves no report's
// page, to anyone: the page is an object in the public bucket, put there by
// the build (jobs::Reporter), and a report names its address.

#include "core/etag.hpp"
#include "db/audit.hpp"
#include "db/database.hpp"
#include "db/repo_reports.hpp"
#include "http/api.hpp"
#include "http/api_support.hpp"
#include "jobs/reports.hpp"

#include <boost/describe/class.hpp>

#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace poni::http {

namespace asio = boost::asio;
using boost::beast::http::verb;
using namespace api_support;

namespace {

// The period's days are the location's, in its time zone (D-109): a report has no zone of its own to ask for.
struct ReportCreateBody {
    std::string period_start;
    std::string period_end;
};
BOOST_DESCRIBE_STRUCT(ReportCreateBody, (), (period_start, period_end))

struct ReportSendBody {
    std::optional<std::vector<std::string>> recipients;  // nothing: every recipient
};
BOOST_DESCRIBE_STRUCT(ReportSendBody, (), (recipients))

}  // namespace

void add_report_routes(Router& router, const Api& api, jobs::Reporter& reporter) {
    const std::string link_base = reporter.link_base();
    const auto settings_etag = [](const model::ReportSettings& settings) { return core::etag(repo::editable(settings)); };

    // A location's report settings and its schedules (D-111): one document, replaced whole with If-Match (D-108).
    router.add(verb::get, "/api/locations/{id}/report-settings", {Access::user, "locations.read"},
               [api, settings_etag](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   co_return respond_tagged(co_await api.query([id = *id](pqxx::work& tx) {
                       // One snapshot for the settings and their schedules, which are two statements: a save between them would give a mix
                       // of both and a tag that matches neither (D-108).
                       tx.exec("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ").no_rows();
                       return repo::served_report_settings(tx, id);
                   }),
                                            settings_etag);
               });

    router.add(verb::put, "/api/locations/{id}/report-settings", {Access::user, "report_settings.update"},
               [api, settings_etag](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   auto body = body_as<repo::ReportSettingsInput>(request);
                   if (!body) co_return body.error();
                   co_return respond_tagged(co_await api.change_if_match(
                                                request, [id = *id](pqxx::work& tx) { return repo::current_report_settings_etag(tx, id); },
                                                [id = *id, settings = std::move(*body)](pqxx::work& tx, audit::Writer& audit) {
                                                    return repo::replace_report_settings(tx, audit, id, settings);
                                                }),
                                            settings_etag);
               });

    router.add(verb::get, "/api/reports", {Access::user, "reports.list"}, [api, link_base](const Request& request) -> asio::awaitable<Response> {
        const QueryParams query(request.query);
        repo::ReportFilter filter;
        bool bad = false;
        filter.location_id = query.integer("location_id", bad);
        filter.status = query.get("status").value_or("");
        std::string sort;  // one key for now: checked, nothing to choose
        read_choice(query, "sort", repo::kReportSorts, sort, bad);
        read_order(query, filter.descending, bad);
        if (!read_page(query, filter.page, bad)) co_return bad_query();
        co_return ok(co_await api.query([filter, link_base](pqxx::work& tx) { return repo::list_reports(tx, filter, link_base); }));
    });

    // "Generate now": a report for any period that is over, built by a job.
    router.add(verb::post, "/api/locations/{id}/reports", {Access::user, "reports.create"},
               [api, link_base](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   const auto body = body_as<ReportCreateBody>(request);
                   if (!body) co_return body.error();
                   const auto start = domain::parse_report_day(body->period_start);
                   const auto end = domain::parse_report_day(body->period_end);
                   if (!start || !end) co_return invalid("\"period_start\" and \"period_end\" must be days, YYYY-MM-DD.");
                   repo::NewReport report{.location_id = *id, .period = {*start, *end}};
                   co_return respond(co_await api.change(request, [report, link_base](pqxx::work& tx, audit::Writer& audit) {
                       return repo::create_report(tx, audit, report, link_base);
                   }), 201);
               });

    add_get_by_id(router, api, "/api/reports/{id}", "reports.read", "report",
                  [link_base](pqxx::work& tx, std::int64_t id) { return repo::get_report(tx, id, link_base); });

    // Sends a ready report to its location's recipients, or some of them (D-104). The request waits until every
    // address was tried, and answers 200 whatever came of each: the report's deliveries say.
    router.add(verb::post, "/api/reports/{id}/send", {Access::user, "reports.send"},
               [api, &reporter](const Request& request) -> asio::awaitable<Response> {
                   // The body first: a bad one is refused before anything is looked up.
                   auto body = optional_body_as<ReportSendBody>(request);
                   if (!body) co_return body.error();
                   const auto id = path_id(request);
                   if (!id) co_return not_found("report");
                   const auto sent = co_await reporter.send(*id, std::move(body->recipients), api.actor(request));
                   co_return respond(sent);
               });

    // Withdraws a ready or failed report for good (D-104): its page moves to the archive and its link stops working.
    // A 502 leaves it "discarding", and calling again finishes it.
    router.add(verb::post, "/api/reports/{id}/discard", {Access::user, "reports.discard"},
               [api, &reporter](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("report");
                   const auto discarded = co_await reporter.discard(*id, api.actor(request));
                   co_return respond(discarded);
               });
}

}  // namespace poni::http
