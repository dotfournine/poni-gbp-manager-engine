// The routes only an administrator may call (D-127 point 5): which they are, held against a list written here, and
// that the authorization hook refuses each of them to staff with 403 admin_only, for the dashboard's cookie and the
// app's token alike, after the session and CSRF checks and before the handler runs.

#include "api_fixture.hpp"
#include "core/rate_limiter.hpp"
#include "http/connect.hpp"

#include <gmock/gmock.h>

#include <set>

using namespace poni;

namespace {

const std::string kStaff = "other@heyponi.com";
constexpr std::string_view kNoSuchId = "999999999";

class AdminRoutes : public test::ApiTest {
protected:
    void SetUp() override {
        ApiTest::SetUp();
        if (HasFatalFailure()) return;
        // The connection routes, as main() adds them; ApiTest::build does not.
        connect_config_.public_url = "http://localhost:5173";
        connect_ = std::make_unique<http::ConnectService>(db(), clock_, google_, limiter_, connect_config_, [](std::string_view) {});
        connect_->add_routes(*router_);
        browser_ = sign_in();
    }

    // Every route marked for administrators, by "<METHOD> <pattern>", with the path a test calls it at.
    std::vector<UserRoute> admin_routes() {
        std::set<std::string> admin;
        for (const auto& route : router_->routes()) {
            if (route.info.access != http::Access::admin) continue;
            std::string pattern;
            for (const auto& segment : route.segments) pattern += "/" + segment;
            admin.insert(std::format("{} {}", std::string_view(boost::beast::http::to_string(route.method)), pattern));
        }
        std::vector<UserRoute> out;
        for (auto& route : user_routes(kNoSuchId)) {
            if (admin.contains(route.name)) out.push_back(std::move(route));
        }
        return out;
    }

    // A body for a changing request: the refusal comes before anything reads it.
    static std::string body_for(verb method) { return method == verb::get ? std::string{} : std::string("{}"); }

    std::string system_settings() { return value<std::string>("SELECT coalesce(json_agg(s)::text, '') FROM system_settings s"); }

    test::FakeHttp google_;
    core::RateLimiter limiter_{io_.get_executor(), clock_};
    core::Config connect_config_;
    std::unique_ptr<http::ConnectService> connect_;
};

TEST_F(AdminRoutes, TheAdminRoutesAreExactlyThese) {
    // A new global route is reviewed with this list: one added as Access::user is not an administrator's by accident.
    std::vector<std::string> names;
    for (const auto& route : admin_routes()) names.push_back(route.name);
    EXPECT_THAT(names, testing::UnorderedElementsAre(
                           "GET /api/notification-rules", "POST /api/notification-rules", "GET /api/notification-rules/{id}",
                           "PATCH /api/notification-rules/{id}", "DELETE /api/notification-rules/{id}",
                           "POST /api/connections/{account}/start", "GET /api/ai/settings", "PATCH /api/ai/settings",
                           "PATCH /api/system/settings", "POST /api/system/auto-reply/resume"));
}

TEST_F(AdminRoutes, StaffAreRefusedEveryAdminRoute) {
    const auto staff_browser = sign_in(staff(kStaff));
    const auto audit = count("audit_log");
    const auto settings = system_settings();
    const auto routes = admin_routes();
    ASSERT_EQ(routes.size(), 10u);
    for (const auto& route : routes) {
        const auto answer = call(route.method, route.path, staff_browser, body_for(route.method));
        EXPECT_EQ(answer.status, 403u) << route.name << ": " << answer.body;
        EXPECT_EQ(error_code(answer), "admin_only") << route.name;
    }
    EXPECT_EQ(count("notification_rules"), 0);
    EXPECT_EQ(count("audit_log"), audit) << "a refusal changes nothing";
    EXPECT_EQ(system_settings(), settings);
}

TEST_F(AdminRoutes, AnAdminPassesEveryAdminRoute) {
    for (const auto& route : admin_routes()) {
        const auto answer = call(route.method, route.path, browser_, body_for(route.method));
        EXPECT_NE(answer.status, 401u) << route.name << ": " << answer.body;
        EXPECT_NE(answer.status, 403u) << route.name << ": " << answer.body;
    }
}

TEST_F(AdminRoutes, TheAppTokenIsTreatedAsTheCookie) {
    // D-127 point 8: the app's session is the dashboard's, as far as the role goes.
    const auto staff_answer = as_app(verb::get, "/api/ai/settings", app_sign_in(staff(kStaff)));
    EXPECT_EQ(staff_answer.status, 403u) << staff_answer.body;
    EXPECT_EQ(error_code(staff_answer), "admin_only");
    const auto admin_answer = as_app(verb::get, "/api/ai/settings", app_sign_in());
    EXPECT_EQ(admin_answer.status, 200u) << admin_answer.body;
}

TEST_F(AdminRoutes, TheCsrfRefusalComesFirst) {
    const auto staff_browser = sign_in(staff(kStaff));
    const auto answer = call(verb::patch, "/api/system/settings", {.cookie = staff_browser.cookie}, "{}");
    EXPECT_EQ(answer.status, 403u);
    EXPECT_EQ(error_code(answer), "csrf_token_invalid");
}

TEST_F(AdminRoutes, TheOpenSystemRoutesStayOpen) {
    const auto staff_browser = sign_in(staff(kStaff));
    for (const auto* path : {"/api/system/settings", "/api/system/status", "/api/ai/usage", "/api/notification-deliveries"}) {
        const auto answer = get(path, staff_browser);
        EXPECT_EQ(answer.status, 200u) << path << ": " << answer.body;
    }
    // It shares its action with the global resume, which is an administrator's; this one is not.
    const auto resume = call(verb::post, "/api/locations/999999999/auto-reply/resume", staff_browser, "{}");
    EXPECT_NE(resume.status, 403u) << resume.body;
}

TEST_F(AdminRoutes, ARoleTakenAwayCountsFromTheNextRequest) {
    ASSERT_EQ(get("/api/ai/settings", browser_).status, 200u);
    exec("UPDATE users SET role = 'staff' WHERE email = 'staff@heyponi.com'");
    const auto answer = get("/api/ai/settings", browser_);
    EXPECT_EQ(answer.status, 403u);
    EXPECT_EQ(error_code(answer), "admin_only");
    EXPECT_EQ(get("/api/clients", browser_).status, 200u) << "the session goes on";
}

}  // namespace
