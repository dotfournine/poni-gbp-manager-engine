// The engine's HTTP layer as main assembles it (router, sign-in, API
// routes), driven without sockets: requests go straight to Router::dispatch.
// Sign-in uses a fake identity provider.
#pragma once

#include "core/crypto.hpp"
#include "db/repo_auth.hpp"
#include "engine_fixture.hpp"
#include "fakes.hpp"
#include "http/api.hpp"
#include "http/auth.hpp"
#include "http/health.hpp"
#include "http/router.hpp"
#include "jobs/analysis.hpp"
#include "jobs/local_posts.hpp"
#include "jobs/post_advisor.hpp"
#include "jobs/reports.hpp"

#include <boost/json/parse.hpp>

#include <algorithm>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace poni::test {

struct Browser {
    std::string cookie;  // the Cookie header this "browser" sends
    std::string csrf;
};

class ApiTest : public EngineTest {
protected:
    using verb = boost::beast::http::verb;

    void SetUp() override {
        EngineTest::SetUp();
        build({});
        add_account_manager();
    }

    // The Workspace connected, and kAccountManager in its directory: every client needs an account manager the directory
    // lists (D-102 point 12). A test of the directory itself clears directory_.users.
    void add_account_manager() {
        tx([&](pqxx::work& tx) {
            const auto box = core::SecretBox::from_base64_key(core::base64_encode(std::string(32, 'k'))).value();
            repo::save_oauth_credentials(tx, box, repo::kWorkspaceCredential, {"client", "secret", "1//refresh"}, "admin@heyponi.com",
                                         clock_.now());
        });
        directory_.users.push_back({.id = "100000000000000000001", .primary_email = std::string(kAccountManager), .full_name = "Morgan Manager"});
    }
    static constexpr std::string_view kAccountManager = "manager@heyponi.com";

    // (Re)builds the HTTP layer with this configuration (sign-in reads it).
    void build(core::Config config, bool with_provider = true) {
        router_ = std::make_unique<http::Router>();
        auth_.reset();
        config_ = std::move(config);
        auth_ = std::make_unique<http::AuthService>(db(), clock_, with_provider ? &provider_ : nullptr, config_);
        router_->set_auth_hook(auth_->hook());
        router_->add(verb::get, "/api/health", {http::Access::anonymous, "system.health"}, http::make_health_handler(db()));
        auth_->add_routes(*router_);
        // The engine always has the three services; a test that does not bring its own gets one made of fakes.
        if (!api_pipeline_ && !own_pipeline_) own_pipeline_.emplace(db(), clock_, own_llm_, queue(), jobs::AnalysisOptions{});
        if (!api_reporter_ && !own_reporter_) own_reporter_.emplace(db(), clock_, own_performance_, own_llm_, own_channel_, &own_store_);
        if (!api_advisor_ && !own_advisor_) own_advisor_.emplace(db(), clock_, own_llm_, own_performance_);
        local_posts_.emplace(db(), clock_, google_local_posts_, google_local_posts_, queue(),
                             jobs::LocalPostOptions{.media_base = api_public_store_ ? api_public_store_->base_url() : std::string{}});
        http::add_api_routes(*router_, db(), clock_, api_options_, api_pipeline_ ? *api_pipeline_ : *own_pipeline_,
                             api_reporter_ ? *api_reporter_ : *own_reporter_, api_public_store_,
                             api_advisor_ ? *api_advisor_ : *own_advisor_, media_, *local_posts_, directory_, config_.signin_domain);
    }

    // What the engine was started with; set before build().
    http::ApiOptions api_options_;
    // The pipeline that writes a draft again when staff ask; set before build(), or one of fakes is used.
    jobs::ReviewPipeline* api_pipeline_ = nullptr;
    // The service that builds, sends and discards reports; set before build(), or one of fakes is used.
    jobs::Reporter* api_reporter_ = nullptr;
    // The public bucket that takes a post's photo; set before build().
    storage::ObjectStore* api_public_store_ = nullptr;
    // The model's help with local posts; set before build(), or one of fakes is used.
    jobs::PostAdvisor* api_advisor_ = nullptr;

    http::Response call(verb method, const std::string& target, const Browser& browser = {}, std::string body = {},
                        std::map<std::string, std::string> headers = {}) {
        http::Request request;
        request.method = method;
        const auto question = target.find('?');
        request.path = target.substr(0, question);
        if (question != std::string::npos) request.query = target.substr(question + 1);
        // A route that takes a file gets its body on disk, as from the server.
        if (router_->body_limit(method, request.path) > http::Router::kDefaultBodyLimit) {
            request.file = test::mapped(body);
        } else {
            request.body = std::move(body);
        }
        request.remote_ip = "203.0.113.10";
        for (auto& [name, value] : headers) request.headers[name] = std::move(value);
        if (!browser.cookie.empty()) request.headers["cookie"] = browser.cookie;
        if (!browser.csrf.empty()) request.headers["x-csrf-token"] = browser.csrf;
        return await(router_->dispatch(std::move(request)));
    }

    http::Response get(const std::string& target, const Browser& browser = {}) { return call(verb::get, target, browser); }

    // Calls as browser_, the signed-in browser of most tests (a fixture sets browser_ = sign_in()).
    http::Response post(const std::string& target, std::string body = "{}") { return call(verb::post, target, browser_, std::move(body)); }
    http::Response put(const std::string& target, std::string body) { return call(verb::put, target, browser_, std::move(body)); }
    http::Response patch(const std::string& target, std::string body) { return call(verb::patch, target, browser_, std::move(body)); }
    http::Response del(const std::string& target) { return call(verb::delete_, target, browser_); }
    // The same with headers of their own: if_match(tag) for a change guarded by If-Match (D-108).
    using Headers = std::map<std::string, std::string>;
    http::Response put(const std::string& target, std::string body, Headers headers) {
        return call(verb::put, target, browser_, std::move(body), std::move(headers));
    }
    http::Response patch(const std::string& target, std::string body, Headers headers) {
        return call(verb::patch, target, browser_, std::move(body), std::move(headers));
    }
    http::Response del(const std::string& target, Headers headers) { return call(verb::delete_, target, browser_, {}, std::move(headers)); }

    // The ETag a GET of `get_target` answers with; the test fails if the GET is not a 200 or has none (D-108).
    std::string etag(const std::string& get_target, const Browser& browser) {
        const auto response = get(get_target, browser);
        EXPECT_EQ(response.status, 200u) << get_target << ": " << response.body;
        auto tag = header(response, "ETag");
        EXPECT_FALSE(tag.empty()) << get_target << " answers without an ETag";
        return tag;
    }
    // The headers of a change made against `tag`.
    static Headers if_match(std::string tag) { return {{"if-match", std::move(tag)}}; }
    // A change of `target` made against the ETag its GET answers with now: what a person who has just read the
    // thing sends. `target` is the thing's single GET as well as its change.
    http::Response put_current(const std::string& target, std::string body) {
        return put(target, std::move(body), if_match(etag(target, browser_)));
    }
    http::Response patch_current(const std::string& target, std::string body) {
        return patch(target, std::move(body), if_match(etag(target, browser_)));
    }
    http::Response del_current(const std::string& target) { return del(target, if_match(etag(target, browser_))); }
    // A GET as browser_ that must answer 200, and its JSON.
    boost::json::value read(const std::string& target) {
        const auto response = get(target, browser_);
        EXPECT_EQ(response.status, 200u) << target << ": " << response.body;
        return json(response);
    }

    // ---- a location's content and reply settings (D-107) ----

    static std::string content_settings_path(std::int64_t location) { return std::format("/api/locations/{}/content-settings", location); }
    static std::string reply_settings_path(std::int64_t location) { return std::format("/api/locations/{}/reply-settings", location); }
    // A save of what the location has with `members` laid on the bundle, as a person who changes a few fields
    // of the form sends it: read, merged, then sent whole with the ETag that was read.
    http::Response save_content_settings(std::int64_t location, std::string_view members) {
        return save_bundle(content_settings_path(location), members);
    }
    http::Response save_reply_settings(std::int64_t location, std::string_view members) {
        return save_bundle(reply_settings_path(location), members);
    }
    static std::string report_settings_path(std::int64_t location) { return std::format("/api/locations/{}/report-settings", location); }
    // The report settings as their PUT sends them (D-111): what their GET answers, without the members of each
    // schedule that only the engine sets.
    static boost::json::object report_settings_input(boost::json::object served) {
        for (auto& schedule : served.at("schedules").as_array()) {
            for (const auto* engines : {"location_id", "location_title", "last_run_on", "created_at", "updated_at"}) schedule.as_object().erase(engines);
        }
        return served;
    }
    // `members` laid on the report settings as read, schedules among them; a member given replaces the stored one whole.
    http::Response save_report_settings(std::int64_t location, std::string_view members) {
        const auto path = report_settings_path(location);
        const auto response = get(path, browser_);
        EXPECT_EQ(response.status, 200u) << path << ": " << response.body;
        const auto body = merge_layer(report_settings_input(json(response).as_object()), boost::json::parse(members).as_object());
        return put(path, boost::json::serialize(body), if_match(header(response, "ETag")));
    }

    http::Response save_bundle(const std::string& path, std::string_view members) {
        const auto response = get(path, browser_);
        EXPECT_EQ(response.status, 200u) << path << ": " << response.body;
        const auto body = merge_layer(json(response).as_object(), boost::json::parse(members).as_object());
        return put(path, boost::json::serialize(body), if_match(header(response, "ETag")));
    }

    // A route of the router's own table that needs a session: its pattern ("/api/clients/{id}"), the path a test
    // calls it at, and its name ("PATCH /api/clients/{id}").
    struct UserRoute {
        verb method;
        std::string pattern;
        std::string path;
        std::string name;
    };
    // Every such route, in the table's order, with `id` in place of each path parameter.
    std::vector<UserRoute> user_routes(std::string_view id) {
        std::vector<UserRoute> out;
        for (const auto& route : router_->routes()) {
            if (route.info.access == http::Access::anonymous) continue;
            UserRoute found{.method = route.method, .pattern = {}, .path = {}, .name = {}};
            for (const auto& segment : route.segments) {
                found.pattern += "/" + segment;
                found.path += "/" + (segment.starts_with('{') ? std::string(id) : segment);
            }
            found.name = std::format("{} {}", std::string_view(boost::beast::http::to_string(route.method)), found.pattern);
            out.push_back(std::move(found));
        }
        return out;
    }

    // Walks the router's own table. Every route that needs a session and whose pattern contains one of `areas`
    // ("" for every route) answers 401 unauthenticated without a session and with a made-up one; with `csrf`, every
    // changing one answers 403 to browser_'s session without the CSRF token. Each call carries `body`, so that a
    // refusal is seen to change nothing. Returns how many routes it checked.
    std::size_t expect_session_and_csrf(std::initializer_list<std::string_view> areas, const std::string& body = "{}", bool csrf = true) {
        std::size_t checked = 0;
        for (const auto& route : user_routes("1")) {
            if (std::ranges::none_of(areas, [&](std::string_view area) { return route.pattern.contains(area); })) continue;
            const auto what = std::format("{} {}", boost::beast::http::to_string(route.method), route.path);
            const auto anonymous = call(route.method, route.path, {}, body);
            EXPECT_EQ(anonymous.status, 401u) << what;
            EXPECT_EQ(error_code(anonymous), "unauthenticated") << what;
            EXPECT_EQ(call(route.method, route.path, {.cookie = "poni_session=made-up-token"}, body).status, 401u) << what;
            if (csrf && route.method != verb::get) EXPECT_EQ(call(route.method, route.path, {.cookie = browser_.cookie}, body).status, 403u) << what;
            ++checked;
        }
        return checked;
    }

    static boost::json::value json(const http::Response& response) { return boost::json::parse(response.body); }

    static std::string error_code(const http::Response& response) {
        return std::string(json(response).at("error").at("code").as_string());
    }
    static std::string error_message(const http::Response& response) {
        return std::string(json(response).at("error").at("message").as_string());
    }

    static std::string header(const http::Response& response, std::string_view name) {
        for (const auto& [key, value] : response.headers) {
            if (key == name) return value;
        }
        return {};
    }

    // The whole Set-Cookie header for `name`, or "".
    static std::string set_cookie(const http::Response& response, std::string_view name) {
        for (const auto& [key, value] : response.headers) {
            if (key == "Set-Cookie" && value.starts_with(std::string(name) + "=")) return value;
        }
        return {};
    }

    // "name=value" from a Set-Cookie header.
    static std::string pair_of(const std::string& set_cookie_header) {
        return set_cookie_header.substr(0, set_cookie_header.find(';'));
    }

    static identity::Identity staff(std::string email = "staff@heyponi.com") {
        return {.subject = "sub-" + email,
                .email = std::move(email),
                .email_verified = true,
                .hosted_domain = "heyponi.com",
                .name = "Staff Member",
                .picture_url = std::nullopt};
    }

    // Runs the Google sign-in flow for `identity` and returns the callback's response.
    http::Response sign_in_response(const identity::Identity& identity) {
        const std::string code = "code-" + identity.subject;
        provider_.identities[code] = identity;
        const auto start = get("/api/auth/google/start");
        const auto flow = pair_of(set_cookie(start, "poni_signin"));
        return get("/api/auth/google/callback?code=" + code + "&state=" + provider_.last_request->state, {.cookie = flow});
    }

    // Makes the user with this address an administrator (D-127) in the test's own database, without an audit entry,
    // so that no test's count of the audit log changes. The one place a test gives a role. The role is read with the
    // session on every request, so a session already made counts from its next request.
    void make_admin(const std::string& email) {
        tx([&](pqxx::work& tx) { tx.exec("UPDATE users SET role = 'admin' WHERE email = $1", pqxx::params{email}); });
    }
    // The default user, staff(), is an administrator after its sign-in, so that the tests of admin routes sign in as
    // nobody else. A test of staff signs in with another address, or clears this.
    bool default_user_is_admin_ = true;

    // Signs in and returns a browser carrying the session.
    Browser sign_in(const identity::Identity& identity = staff()) {
        const auto response = sign_in_response(identity);
        if (default_user_is_admin_ && identity.email == staff().email) make_admin(identity.email);
        Browser browser{.cookie = pair_of(set_cookie(response, auth_->session_cookie_name()))};
        browser.csrf = std::string(json(get("/api/session", browser)).at("csrf_token").as_string());
        return browser;
    }

    // ---- the phone app (D-095) ----

    // A PKCE verifier as the app makes one.
    static inline const std::string kAppVerifier = "the-apps-verifier-0123456789-abcdefghijklmnop";

    // The header a request of the app carries its token in.
    static std::map<std::string, std::string> bearer(const std::string& token) { return {{"authorization", "Bearer " + token}}; }
    // A request as the app sends it: its token, no cookie and no CSRF token.
    http::Response as_app(verb method, const std::string& target, const std::string& token, std::string body = {},
                          std::map<std::string, std::string> headers = {}) {
        headers.merge(bearer(token));
        return call(method, target, {}, std::move(body), std::move(headers));
    }

    // The address the app opens in its browser sheet.
    static std::string app_start(const std::string& challenge = http::s256_challenge(kAppVerifier)) {
        return "/api/auth/google/start?client=ios&code_challenge=" + challenge;
    }

    // Runs the Google sign-in flow for `identity` as the app's browser sheet does, and returns the callback's response.
    http::Response app_sign_in_response(const identity::Identity& identity, const std::string& challenge = http::s256_challenge(kAppVerifier)) {
        const std::string code = "code-" + identity.subject;
        provider_.identities[code] = identity;
        const auto start = get(app_start(challenge));
        const auto flow = pair_of(set_cookie(start, "poni_signin"));
        return get("/api/auth/google/callback?code=" + code + "&state=" + provider_.last_request->state, {.cookie = flow});
    }

    // The one-time code in the callback's redirect to the app; "" if it went anywhere else.
    static std::string app_code(const http::Response& callback) {
        constexpr std::string_view to_app = "gbpmanager://auth?code=";
        const auto location = header(callback, "Location");
        return location.starts_with(to_app) ? location.substr(to_app.size()) : std::string{};
    }

    http::Response exchange(const std::string& code, const std::string& verifier = kAppVerifier) {
        return call(verb::post, "/api/auth/app-token", {}, boost::json::serialize(boost::json::object{{"code", code}, {"code_verifier", verifier}}));
    }

    // Signs in as the app and returns its token.
    std::string app_sign_in(const identity::Identity& identity = staff()) {
        const auto answer = exchange(app_code(app_sign_in_response(identity)));
        EXPECT_EQ(answer.status, 200u) << answer.body;
        if (default_user_is_admin_ && identity.email == staff().email) make_admin(identity.email);
        return answer.status == 200 ? std::string(json(answer).at("token").as_string()) : std::string{};
    }

    FakeIdentityProvider provider_;
    // The Workspace directory the users' routes read (D-106 point 8); empty unless a test lists people in it.
    FakeDirectory directory_;
    // Google's media host, which a copy of a post made at Google downloads its photos from (D-114); a test
    // scripts the addresses it serves.
    FakeMediaDownloader media_;
    // The posts at "Google" that a person's refresh of one post reads (D-114 point 3), and the jobs' object
    // that reads them; build() makes it over this fake.
    FakeLocalPosts google_local_posts_;
    std::optional<jobs::LocalPosts> local_posts_;
    // What the services of fakes stand on, for a test that brings none of its own.
    FakeLlm own_llm_;
    FakePerformance own_performance_;
    // Without a bucket a report is not even started (D-104).
    FakeStore own_store_;
    // Where its reports' emails go.
    FakeChannel own_channel_;
    std::optional<jobs::ReviewPipeline> own_pipeline_;
    std::optional<jobs::Reporter> own_reporter_;
    std::optional<jobs::PostAdvisor> own_advisor_;
    Browser browser_;
    // What the engine was started with, as far as sign-in goes; build() sets it.
    core::Config config_;
    std::unique_ptr<http::Router> router_;
    std::unique_ptr<http::AuthService> auth_;
};

}  // namespace poni::test
