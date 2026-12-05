#include "http/api.hpp"

#include "http/api_support.hpp"
#include "connectors/workspace/directory.hpp"
#include "core/etag.hpp"
#include "core/text.hpp"
#include "core/version.hpp"
#include "db/audit.hpp"
#include "db/repo_catalog.hpp"
#include "db/repo_reviews.hpp"
#include "domain/go_live.hpp"

#include <algorithm>
#include <format>

namespace poni::http {

namespace asio = boost::asio;
using boost::beast::http::verb;

using namespace api_support;

void add_api_routes(Router& router, db::Database& db, const core::Clock& clock, ApiOptions options, jobs::ReviewPipeline& pipeline,
                    jobs::Reporter& reporter, storage::ObjectStore* public_store, jobs::PostAdvisor& advisor,
                    google::MediaDownloader& media, jobs::LocalPosts& local_posts, workspace::Directory& directory,
                    const std::string& signin_domain) {
    const Api api{db, clock, std::move(options)};

    // A client's account manager is whoever the Workspace directory lists under the address given, checked as a
    // colleague made a user is (D-102 point 12); their address and name are the directory's, never the request's.
    const auto account_manager = [api, &directory, signin_domain](std::string email) -> asio::awaitable<repo::Result<repo::AccountManager>> {
        email = text::ascii_lower(text::trim(email));
        auto person = co_await find_staff_member(api, directory, signin_domain, [email](const workspace::DirectoryUser& p) {
            return text::ascii_lower(p.primary_email) == email;
        });
        if (!person) {
            if (person.error().kind == repo::Failure::Kind::not_found) {
                co_return repo::invalid("\"account_manager_email\" must be the address of a person in PONI's Workspace directory.");
            }
            co_return std::unexpected(person.error());
        }
        co_return repo::AccountManager{.email = text::ascii_lower(person->primary_email), .name = person->full_name};
    };

    // ---- clients -----------------------------------------------------------------

    router.add(verb::get, "/api/clients", {Access::user, "clients.list"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const QueryParams query(request.query);
                   repo::ClientFilter filter;
                   bool bad = false;
                   filter.archived = query.boolean("archived", bad);
                   filter.q = query.get("q").value_or("");
                   if (!read_page(query, filter.page, bad)) co_return bad_query();
                   co_return ok(co_await api.query([filter](pqxx::work& tx) { return repo::list_clients(tx, filter); }));
               });

    router.add(verb::post, "/api/clients", {Access::user, "clients.create"},
               [api, account_manager](const Request& request) -> asio::awaitable<Response> {
                   const auto client = body_as<repo::NewClient>(request);
                   if (!client) co_return client.error();
                   auto manager = co_await account_manager(client->account_manager_email);
                   if (!manager) co_return respond(manager.error());
                   co_return respond(co_await api.change(request, [client = *client, manager = *manager](pqxx::work& tx, audit::Writer& audit) {
                       return repo::create_client(tx, audit, client, manager);
                   }), 201);
               });

    // A client's ETag covers what its PATCH can set (D-108).
    const auto client_etag = [](const model::Client& client) { return core::etag(repo::editable(client)); };

    add_get_by_id(router, api, "/api/clients/{id}", "clients.read", "client", repo::get_client, client_etag);

    router.add(verb::patch, "/api/clients/{id}", {Access::user, "clients.update"},
               [api, client_etag, account_manager](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("client");
                   const auto patch = body_as<repo::ClientPatch>(request);
                   if (!patch) co_return patch.error();
                   // The stored manager is kept without asking the directory: one who has since left stays (D-102 point 12).
                   std::optional<repo::AccountManager> manager;
                   const auto stored = co_await api.query([id = *id](pqxx::work& tx) { return repo::get_client(tx, id); });
                   if (patch->account_manager_email && !(stored && stored->account_manager_email ==
                                                                       text::ascii_lower(text::trim(*patch->account_manager_email)))) {
                       auto found = co_await account_manager(*patch->account_manager_email);
                       if (!found) co_return respond(found.error());
                       manager = std::move(*found);
                   }
                   co_return respond_tagged(co_await api.change_if_match(
                                                request, [id = *id](pqxx::work& tx) { return repo::current_client_etag(tx, id); },
                                                [id = *id, patch = *patch, manager](pqxx::work& tx, audit::Writer& audit) {
                                                    return repo::update_client(tx, audit, id, patch, manager);
                                                }),
                                            client_etag);
               });

    router.add(verb::delete_, "/api/clients/{id}", {Access::user, "clients.delete"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("client");
                   co_return respond(co_await api.change_if_match(
                                         request, [id = *id](pqxx::work& tx) { return repo::current_client_etag(tx, id); },
                                         [id = *id](pqxx::work& tx, audit::Writer& audit) { return repo::delete_client(tx, audit, id); }),
                                     Response::no_content());
               });

    // ---- locations ---------------------------------------------------------------

    router.add(verb::get, "/api/locations", {Access::user, "locations.list"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const QueryParams query(request.query);
                   repo::LocationFilter filter;
                   bool bad = false;
                   filter.client_id = query.integer("client_id", bad);
                   filter.enabled = query.boolean("enabled", bad);
                   read_choice(query, "auto_reply", repo::kAutoReplyStates, filter.auto_reply, bad);
                   read_choice(query, "go_live_status", domain::kGoLiveStatuses, filter.go_live_status, bad);
                   filter.q = query.get("q").value_or("");
                   if (!read_page(query, filter.page, bad)) co_return bad_query();
                   co_return ok(co_await api.query(
                       [filter, now = api.clock.now()](pqxx::work& tx) { return repo::list_locations(tx, filter, now); }));
               });

    // Before "/api/locations/{id}" would matter: the two differ in method.
    router.add(verb::post, "/api/locations/discover", {Access::user, "locations.discover"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   co_await api.change(request, [](pqxx::work& tx, audit::Writer& audit) { repo::request_discovery(tx, audit); });
                   co_return enqueued();
               });

    // A location's ETag covers what its PATCH can set, and nothing a discovery or a poll writes (D-108).
    const auto location_etag = [](const model::Location& location) { return core::etag(repo::editable(location)); };

    add_get_by_id(
        router, api, "/api/locations/{id}", "locations.read", "location",
        [&clock = api.clock](pqxx::work& tx, std::int64_t id) { return repo::get_location(tx, id, clock.now()); }, location_etag);

    router.add(verb::patch, "/api/locations/{id}", {Access::user, "locations.update"},
               [api, location_etag](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   const auto patch = body_as<repo::LocationPatch>(request);
                   if (!patch) co_return patch.error();
                   co_return respond_tagged(co_await api.change_if_match(
                                                request, [id = *id](pqxx::work& tx) { return repo::current_location_etag(tx, id); },
                                                [id = *id, patch = *patch](pqxx::work& tx, audit::Writer& audit) {
                                                    return repo::update_location(tx, audit, id, patch);
                                                }),
                                            location_etag);
               });

    // ---- reviews -----------------------------------------------------------------

    router.add(verb::get, "/api/reviews", {Access::user, "reviews.list"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const QueryParams query(request.query);
                   repo::ReviewFilter filter;
                   bool bad = false;
                   filter.location_id = query.integer("location_id", bad);
                   for (const auto& rating : query.all("rating")) {
                       if (rating.size() == 1 && rating[0] >= '1' && rating[0] <= '5') {
                           filter.ratings.push_back(rating[0] - '0');
                       } else {
                           bad = true;
                       }
                   }
                   read_choice(query, "status", repo::kReviewStatuses, filter.status, bad);
                   filter.language = query.get("language").value_or("");
                   filter.has_reply = query.boolean("has_reply", bad);
                   filter.q = query.get("q").value_or("");
                   filter.analyzed = query.boolean("analyzed", bad);
                   filter.flagged = query.boolean("flagged", bad);
                   filter.manipulation = query.boolean("manipulation", bad);
                   filter.ignored = query.boolean("ignored", bad);
                   filter.has_draft = query.boolean("has_draft", bad);
                   read_choice(query, "sentiment", domain::kSentiments, filter.sentiment, bad);
                   read_choice(query, "route", repo::kDraftRoutes, filter.route, bad);
                   read_choice(query, "draft_status", repo::kDraftStatuses, filter.draft_status, bad);
                   read_choice(query, "sort", repo::kReviewSorts, filter.sort, bad);
                   read_order(query, filter.descending, bad);
                   if (!read_page(query, filter.page, bad)) co_return bad_query();
                   co_return ok(co_await api.query([filter](pqxx::work& tx) { return repo::list_reviews(tx, filter); }));
               });

    add_get_by_id(router, api, "/api/reviews/{id}", "reviews.read", "review", repo::get_review);

    add_get_by_id(router, api, "/api/reviews/{id}/events", "reviews.read", "review",
                  [](pqxx::work& tx, std::int64_t id) -> std::optional<model::ReviewEventList> {
                      if (!repo::get_review(tx, id)) return std::nullopt;
                      return repo::list_review_events(tx, id);
                  });

    // ---- audit log and status ----------------------------------------------------

    router.add(verb::get, "/api/audit-log", {Access::user, "audit.list"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const QueryParams query(request.query);
                   repo::AuditFilter filter;
                   bool bad = false;
                   filter.action = query.get("action").value_or("");
                   filter.object_type = query.get("object_type").value_or("");
                   filter.object_id = query.get("object_id").value_or("");
                   filter.actor = query.get("actor").value_or("");
                   filter.location_id = query.integer("location_id", bad);
                   if (!read_page(query, filter.page, bad)) co_return bad_query();
                   filter.admin = request.principal->role == "admin";
                   filter.visible_locations = request.principal->visible_locations;
                   co_return ok(co_await api.query([filter](pqxx::work& tx) { return repo::list_audit(tx, filter); }));
               });

    router.add(verb::get, "/api/system/status", {Access::user, "system.status"},
               [api](const Request&) -> asio::awaitable<Response> {
                   const auto now = api.clock.now();
                   auto status = co_await api.query([now](pqxx::work& tx) { return repo::system_status(tx, now); });
                   status.version = std::string(core::kVersion);
                   status.pubsub.enabled = api.options.pubsub_enabled;
                   status.connect_configured = api.options.connect_configured;
                   status.workspace.admin_group = api.options.admin_group;
                   status.ai.providers = api.options.llm_providers;
                   status.ai.llm_configured = std::ranges::contains(api.options.llm_providers, status.ai.models.analyzer.provider) &&
                                              std::ranges::contains(api.options.llm_providers, status.ai.models.generator.provider);
                   co_return ok(status);
               });

    add_analysis_routes(router, api);
    add_reply_routes(router, api, pipeline);
    add_auto_reply_routes(router, api);
    add_go_live_routes(router, api);
    add_local_post_routes(router, api, public_store, advisor, media, local_posts);
    add_report_routes(router, api, reporter);
    add_user_routes(router, api, directory, signin_domain);
}

}  // namespace poni::http
