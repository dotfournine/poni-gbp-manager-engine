// The staff check (D-106 points 4 to 7, D-127) against a real PostgreSQL and a
// fake Workspace directory: who is disabled and enabled for what the directory's
// list says, who is admin for what the admin group says, what a disable ends,
// and every way a run changes nothing.

#include "core/crypto.hpp"
#include "db/repo_auth.hpp"
#include "db/repo_users.hpp"
#include "engine_fixture.hpp"
#include "fakes.hpp"
#include "jobs/scheduler.hpp"
#include "jobs/staff_check.hpp"
#include "jobs/worker.hpp"

#include <boost/asio/error.hpp>
#include <boost/system/system_error.hpp>
#include <gtest/gtest.h>

#include <format>
#include <string>
#include <vector>

using namespace poni;
using namespace std::chrono_literals;
using repo::DirectoryAnswer;

namespace {

constexpr std::string_view kAdmin = "admin@example.com";
constexpr std::string_view kGroup = "admins@example.com";

class StaffCheckTest : public test::EngineTest {
protected:
    void SetUp() override {
        EngineTest::SetUp();
        if (HasFatalFailure()) return;
        connect(kAdmin);
        admin_ = add_user("100", kAdmin, "Ada Admin");
        // The connected administrator, as a custom role shows them.
        directory_.users.push_back({.id = "100", .primary_email = std::string(kAdmin), .full_name = "Ada Admin", .is_delegated_admin = true});
        check_.emplace(db(), clock_, directory_, 300s, "/Role Accounts");
    }

    // The directory's entry for a person.
    void list(std::string_view id, std::string_view email, std::string_view full_name, bool suspended = false, bool archived = false,
              std::string_view org_unit_path = "/") {
        directory_.users.push_back({.id = std::string(id),
                                    .primary_email = std::string(email),
                                    .full_name = std::string(full_name),
                                    .suspended = suspended,
                                    .archived = archived,
                                    .org_unit_path = std::string(org_unit_path)});
    }

    void run() { await(check_->run()); }

    // The Workspace administrator's connection, as the connect callback stores it, at the clock's now.
    void connect(std::string_view email) {
        tx([&](pqxx::work& tx) {
            repo::save_oauth_credentials(tx, box_, repo::kWorkspaceCredential, {"client", "secret", "1//refresh"}, std::string(email),
                                         clock_.now());
        });
    }

    // A user as a sign-in leaves one, with a Google id of digits.
    std::int64_t add_user(std::string_view sub, std::string_view email, std::string_view name, std::string_view status = "active") {
        const auto now = db::to_timestamptz(clock_.now());
        return stored(std::format("INSERT INTO users (google_sub, email, name, status, created_at, last_login_at) "
                                  "VALUES ('{}', '{}', '{}', '{}', '{}', '{}') RETURNING id",
                                  sub, email, name, status, now, now));
    }

    // A dashboard session, a phone app session with its device, and an unspent app code of `user`.
    void sign_in_everywhere(std::int64_t user) {
        const auto now = db::to_timestamptz(clock_.now());
        const auto id = std::to_string(user);
        exec(std::format("INSERT INTO sessions (token_hash, user_id, kind, csrf_token, created_at, last_seen_at, expires_at) "
                         "VALUES ('browser-{0}', {0}, 'browser', 'csrf', '{1}', '{1}', '{1}'::timestamptz + interval '7 days')",
                         id, now));
        exec(std::format("INSERT INTO sessions (token_hash, user_id, kind, csrf_token, created_at, last_seen_at, expires_at) "
                         "VALUES ('app-{0}', {0}, 'app', NULL, '{1}', '{1}', '{1}'::timestamptz + interval '90 days')",
                         id, now));
        exec(std::format("INSERT INTO devices (session_token_hash, apns_token, app_version, created_at, updated_at) "
                         "VALUES ('app-{0}', '{1}', '1.0', '{2}', '{2}')",
                         id, std::format("{:064x}", user), now));
        exec(std::format("INSERT INTO app_sign_in_codes (code_hash, user_id, code_challenge, first_sign_in, expires_at) "
                         "VALUES ('code-{0}', {0}, 'challenge', false, '{1}'::timestamptz + interval '60 seconds')",
                         id, now));
    }

    // The credential's `updated_at` as staff_to_check reads it: the connection a run read the list through.
    std::string read_through() {
        return value<std::string>("SELECT " + db::iso("updated_at") + " FROM credentials WHERE name = 'workspace'");
    }

    repo::StaffCheckResult apply(const std::vector<repo::StaffFinding>& findings, const repo::RoleRule& rule = {}) {
        return apply(read_through(), findings, rule);
    }
    repo::StaffCheckResult apply(const std::string& read_through, const std::vector<repo::StaffFinding>& findings,
                                 const repo::RoleRule& rule = {}) {
        return tx([&](pqxx::work& tx) { return repo::apply_staff_check(tx, read_through, findings, rule, clock_.now()); });
    }

    // The job with the admin group and the initial admin set (D-127).
    void with_roles(std::optional<std::string> group = std::string(kGroup), std::optional<std::string> initial_admin = std::nullopt) {
        check_.emplace(db(), clock_, directory_, 300s, "/Role Accounts", std::move(group), std::move(initial_admin));
    }
    void make_admin(std::int64_t user) { exec(std::format("UPDATE users SET role = 'admin' WHERE id = {}", user)); }
    std::string role(std::int64_t user) { return value<std::string>(std::format("SELECT role FROM users WHERE id = {}", user)); }
    long role_changes(std::int64_t user, std::string_view after, std::string_view why) {
        return count(std::format("audit_log WHERE action = 'user.role_change' AND actor = 'system:workspace' AND object_id = '{}' AND "
                                 "after->>'role' = '{}' AND (after->>'source' = '{}' OR after->>'reason' = '{}')",
                                 user, after, why, why));
    }
    std::string workspace_error() {
        return value<std::string>("SELECT coalesce(last_error, '') FROM integration_status WHERE name = 'workspace'");
    }

    std::string status(std::int64_t user) { return value<std::string>(std::format("SELECT status FROM users WHERE id = {}", user)); }
    bool role_account(std::int64_t user) { return value<bool>(std::format("SELECT role_account FROM users WHERE id = {}", user)); }
    std::string name(std::int64_t user) { return value<std::string>(std::format("SELECT name FROM users WHERE id = {}", user)); }
    long sessions_of(std::int64_t user) { return count(std::format("sessions WHERE user_id = {}", user)); }
    long devices_of(std::int64_t user) {
        return count(std::format("devices d WHERE d.session_token_hash IN ('browser-{0}', 'app-{0}')", user));
    }
    long codes_of(std::int64_t user) { return count(std::format("app_sign_in_codes WHERE user_id = {}", user)); }
    long entries(std::string_view action, std::int64_t user) {
        return count(std::format("audit_log WHERE action = '{}' AND actor = 'system:workspace' AND object_type = 'user' AND object_id = '{}'",
                                 action, user));
    }
    long notices(std::string_view subject) { return count(std::format("notification_deliveries WHERE subject = '{}'", subject)); }
    long all_entries() { return count("audit_log"); }
    long all_notices() { return count("notification_deliveries"); }

    core::SecretBox box_ = core::SecretBox::from_base64_key(core::base64_encode(std::string(32, 'k'))).value();
    std::int64_t admin_ = 0;
    test::FakeDirectory directory_;
    std::optional<jobs::StaffCheck> check_;
};

class StaffCheckApply : public StaffCheckTest {};
class StaffCheck : public StaffCheckTest {};

}  // namespace

// ---- apply_staff_check, called with findings -------------------------------------------------

TEST_F(StaffCheckApply, ASuspendedAccountIsDisabledAndItsSessionsDevicesAndCodesAreGone) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    sign_in_everywhere(sam);
    ASSERT_EQ(sessions_of(sam), 2);
    ASSERT_EQ(devices_of(sam), 1);
    ASSERT_EQ(codes_of(sam), 1);

    const auto result = apply({{.user_id = sam, .answer = DirectoryAnswer::suspended, .full_name = "Sam Staff"}});

    EXPECT_EQ(result.disabled, 1);
    EXPECT_FALSE(result.stale);
    EXPECT_EQ(status(sam), "disabled");
    EXPECT_EQ(sessions_of(sam), 0);
    EXPECT_EQ(devices_of(sam), 0);
    EXPECT_EQ(codes_of(sam), 0);
    EXPECT_EQ(count("users WHERE email = 'sam@example.com' AND name = 'Sam Staff' AND google_sub = '200'"), 1)
        << "a disabled user's row is never deleted";
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.disable' AND object_id = '{}' AND after->>'reason' = 'suspended'", sam)),
              1);
    EXPECT_EQ(notices("A staff account was disabled: sam@example.com"), 1);
    EXPECT_EQ(count("notification_deliveries WHERE event_type = 'system_problem' AND link_path = '/#/status' AND body LIKE "
                    "'%suspended%' AND body LIKE '%still appear everywhere as inactive%' AND body LIKE '%still goes out%'"),
              1);

    // Their old cookie and app token find no session: a 401.
    const domain::SessionLifetimes lifetimes;
    tx([&](pqxx::work& tx) {
        EXPECT_FALSE(repo::find_session(tx, std::format("browser-{}", sam), domain::SessionKind::browser, clock_.now(), lifetimes));
        EXPECT_FALSE(repo::find_session(tx, std::format("app-{}", sam), domain::SessionKind::app, clock_.now(), lifetimes));
        // Still listed, as disabled, for everyone who asks for all.
        const auto all = repo::list_users(tx, "all").items;
        const auto listed = std::ranges::find(all, sam, &model::User::id);
        ASSERT_NE(listed, all.end());
        EXPECT_EQ(listed->status, "disabled");
    });
}

TEST_F(StaffCheckApply, AnArchivedAccountIsDisabled) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    EXPECT_EQ(apply({{.user_id = sam, .answer = DirectoryAnswer::archived, .full_name = "Sam Staff"}}).disabled, 1);
    EXPECT_EQ(status(sam), "disabled");
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.disable' AND object_id = '{}' AND after->>'reason' = 'archived'", sam)),
              1);
}

TEST_F(StaffCheckApply, AMissingAccountIsDisabledAsDeletedAndItsNoticeNamesTheRoleAndAnotherWorkspace) {
    const auto sam = add_user("200", "sam@other.example", "Sam Staff");
    EXPECT_EQ(apply({{.user_id = sam, .answer = DirectoryAnswer::missing}}).disabled, 1);
    EXPECT_EQ(status(sam), "disabled");
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.disable' AND object_id = '{}' AND after->>'reason' = 'deleted'", sam)),
              1);
    EXPECT_EQ(count("notification_deliveries WHERE subject = 'A staff account was disabled: sam@other.example' AND body LIKE "
                    "'%no longer in the Workspace directory''s list%' AND body LIKE '%role may not cover them%' AND body LIKE "
                    "'%another Workspace than the administrator''s%'"),
              1);
}

TEST_F(StaffCheckApply, EveryOneOfTenMissingAtOnceIsDisabled) {
    std::vector<repo::StaffFinding> findings;
    for (int i = 0; i < 10; ++i) {
        findings.push_back({.user_id = add_user(std::to_string(300 + i), std::format("staff{}@example.com", i), "Staff"),
                            .answer = DirectoryAnswer::missing});
    }
    EXPECT_EQ(apply(findings).disabled, 10) << "no limit per run (the owner)";
    EXPECT_EQ(count("users WHERE status = 'disabled'"), 10);
    EXPECT_EQ(count("notification_deliveries WHERE subject LIKE 'A staff account was disabled: %'"), 10);
}

TEST_F(StaffCheckApply, AReinstatedAccountIsEnabledAndNoSessionComesBack) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    sign_in_everywhere(sam);
    apply({{.user_id = sam, .answer = DirectoryAnswer::suspended, .full_name = "Sam Staff"}});
    clock_.advance(5min);

    const auto result = apply({{.user_id = sam, .answer = DirectoryAnswer::present, .full_name = "Sam Staff"}});

    EXPECT_EQ(result.enabled, 1);
    EXPECT_EQ(result.disabled, 0);
    EXPECT_EQ(status(sam), "active");
    EXPECT_EQ(sessions_of(sam), 0) << "an enable creates no session, and the old ones are gone for good";
    EXPECT_EQ(entries("user.enable", sam), 1);
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.enable' AND object_id = '{}' AND after->>'reason' = 'present'", sam)), 1);
    EXPECT_EQ(notices("A staff account is active again: sam@example.com"), 1);

    // A new sign-in works.
    tx([&](pqxx::work& tx) {
        const auto signed_in = repo::upsert_user(tx, {.google_sub = "200", .email = "sam@example.com", .name = "Sam Staff"}, clock_.now());
        EXPECT_FALSE(signed_in.disabled);
    });
}

TEST_F(StaffCheckApply, ADisabledAccountStillSuspendedOrStillMissingStaysDisabledWithNoSecondEntryOrNotice) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    const auto kim = add_user("201", "kim@example.com", "Kim Staff");
    apply({{.user_id = sam, .answer = DirectoryAnswer::suspended, .full_name = "Sam Staff"}, {.user_id = kim, .answer = DirectoryAnswer::missing}});
    clock_.advance(5min);

    const auto result =
        apply({{.user_id = sam, .answer = DirectoryAnswer::suspended, .full_name = "Sam Staff"}, {.user_id = kim, .answer = DirectoryAnswer::missing}});

    EXPECT_EQ(result.disabled, 0);
    EXPECT_EQ(result.enabled, 0);
    EXPECT_EQ(status(sam), "disabled");
    EXPECT_EQ(status(kim), "disabled");
    EXPECT_EQ(entries("user.disable", sam), 1);
    EXPECT_EQ(entries("user.disable", kim), 1);
    EXPECT_EQ(count("notification_deliveries WHERE subject LIKE 'A staff account was disabled: %'"), 2);
}

TEST_F(StaffCheckApply, AConnectionMadeSinceTheReadChangesNothing) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    const auto old = read_through();
    // save_credential writes the caller's now: without the clock moving, the second save would look like the first.
    clock_.advance(1s);
    connect("other-admin@example.com");
    const auto before = all_entries();

    const auto result = apply(old, {{.user_id = sam, .answer = DirectoryAnswer::suspended, .full_name = "Another Name"}});

    EXPECT_TRUE(result.stale);
    EXPECT_EQ(result.disabled, 0);
    EXPECT_EQ(status(sam), "active");
    EXPECT_EQ(name(sam), "Sam Staff");
    EXPECT_EQ(all_entries(), before);
    EXPECT_EQ(all_notices(), 0);
}

TEST_F(StaffCheckApply, NoConnectionChangesNothing) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    const auto old = read_through();
    exec("DELETE FROM credentials WHERE name = 'workspace'");

    const auto result = apply(old, {{.user_id = sam, .answer = DirectoryAnswer::missing}});

    EXPECT_TRUE(result.stale);
    EXPECT_EQ(status(sam), "active");
    EXPECT_EQ(all_notices(), 0);
}

TEST_F(StaffCheckApply, TheSameFindingsTwiceChangeAndRecordNothingTheSecondTime) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    const auto kim = add_user("201", "kim@example.com", "Kim Staff", "disabled");
    const std::vector<repo::StaffFinding> findings{{.user_id = sam, .answer = DirectoryAnswer::suspended, .full_name = "Sam Q. Staff"},
                                                   {.user_id = kim, .answer = DirectoryAnswer::present, .full_name = "Kim Staff"}};
    const auto first = apply(findings);
    EXPECT_EQ(first.disabled, 1);
    EXPECT_EQ(first.enabled, 1);
    const auto entries_after_first = all_entries();
    const auto notices_after_first = all_notices();

    const auto second = apply(findings);

    EXPECT_EQ(second.disabled, 0);
    EXPECT_EQ(second.enabled, 0);
    EXPECT_EQ(all_entries(), entries_after_first);
    EXPECT_EQ(all_notices(), notices_after_first);
}

TEST_F(StaffCheckApply, ANameFollowsTheDirectory) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    apply({{.user_id = sam, .answer = DirectoryAnswer::present, .full_name = "Samantha Staff"}});

    EXPECT_EQ(name(sam), "Samantha Staff");
    EXPECT_EQ(status(sam), "active");
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.update' AND actor = 'system:workspace' AND object_id = '{}' AND "
                                "before->>'name' = 'Sam Staff' AND after->>'name' = 'Samantha Staff' AND after->>'source' = 'directory'",
                                sam)),
              1);
    EXPECT_EQ(all_notices(), 0) << "a name is no notice";
}

TEST_F(StaffCheckApply, ARoleAccountFollowsTheDirectoryAndAMissingUserKeepsTheirs) {
    const auto desk = add_user("200", "desk@example.com", "Front Desk");
    const auto gone = add_user("201", "gone@example.com", "Gone Desk");
    exec(std::format("UPDATE users SET role_account = true WHERE id = {}", gone));
    apply({{.user_id = desk, .answer = DirectoryAnswer::present, .full_name = "Front Desk", .role_account = true},
           {.user_id = gone, .answer = DirectoryAnswer::missing}});

    EXPECT_TRUE(role_account(desk));
    EXPECT_TRUE(role_account(gone)) << "a user the list does not hold keeps the flag they had";
    EXPECT_EQ(status(desk), "active") << "a role account is not disabled for being one";
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.update' AND actor = 'system:workspace' AND object_id = '{}' AND "
                                "(before->>'role_account')::boolean = false AND (after->>'role_account')::boolean = true AND "
                                "after->>'source' = 'directory'",
                                desk)),
              1);

    const auto entries_before = all_entries();
    apply({{.user_id = desk, .answer = DirectoryAnswer::present, .full_name = "Front Desk", .role_account = true}});
    EXPECT_EQ(all_entries(), entries_before) << "the same flag is not written again";

    apply({{.user_id = desk, .answer = DirectoryAnswer::present, .full_name = "Front Desk", .role_account = false}});
    EXPECT_FALSE(role_account(desk)) << "an account moved out of the unit is a person again";
}

TEST_F(StaffCheckApply, AnEmptyNameInTheDirectoryChangesNothing) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    const auto before = all_entries();
    apply({{.user_id = sam, .answer = DirectoryAnswer::present, .full_name = ""},
           {.user_id = admin_, .answer = DirectoryAnswer::present, .full_name = "Ada Admin"}});
    EXPECT_EQ(name(sam), "Sam Staff");
    EXPECT_EQ(name(admin_), "Ada Admin");
    EXPECT_EQ(all_entries(), before) << "neither an empty name nor the same name is written";
}

TEST_F(StaffCheckApply, ADisableIsOneAuditEntryByTheWorkspaceWithItsReasonAndTheSessionsEnded) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    sign_in_everywhere(sam);
    apply({{.user_id = sam, .answer = DirectoryAnswer::suspended, .full_name = "Sam Staff"}});

    EXPECT_EQ(entries("user.disable", sam), 1);
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.disable' AND object_id = '{}' AND actor_type = 'system' AND "
                                "before->>'status' = 'active' AND after->>'status' = 'disabled' AND after->>'reason' = 'suspended' AND "
                                "(after->>'sessions_ended')::int = 2",
                                sam)),
              1);
}

// ---- the job, with the fake directory ---------------------------------------------------------

TEST_F(StaffCheck, OneRunReadsTheListOnceAndDisablesASuspendedUser) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    sign_in_everywhere(sam);
    list("200", "sam@example.com", "Sam Staff", /*suspended=*/true);

    run();

    EXPECT_EQ(directory_.lists, 1) << "one list, every page, and no get of one user";
    EXPECT_EQ(status(sam), "disabled");
    EXPECT_EQ(sessions_of(sam), 0);
    EXPECT_EQ(status(admin_), "active");
    EXPECT_EQ(entries("user.disable", sam), 1);
    EXPECT_EQ(notices("A staff account was disabled: sam@example.com"), 1);
    // The status page shows the run's outcome under workspace.
    tx([&](pqxx::work& tx) {
        const auto workspace = repo::integration(tx, repo::kWorkspaceStatus);
        EXPECT_TRUE(workspace.last_ok_at);
        EXPECT_FALSE(workspace.last_error);
    });
    EXPECT_EQ(count("integration_status WHERE name = 'workspace' AND (detail->>'listed')::int = 2 AND (detail->>'disabled')::int = 1 "
                    "AND (detail->>'enabled')::int = 0"),
              1);
}

TEST_F(StaffCheck, ARunMarksTheUsersInTheRoleAccountsUnit) {
    const auto desk = add_user("200", "desk@example.com", "Front Desk");
    const auto inbox = add_user("201", "inbox@example.com", "Shared Inbox");
    const auto sam = add_user("202", "sam@example.com", "Sam Staff");
    list("200", "desk@example.com", "Front Desk", false, false, "/Role Accounts");
    list("201", "inbox@example.com", "Shared Inbox", false, false, "/Role Accounts/Mailboxes");
    list("202", "sam@example.com", "Sam Staff", false, false, "/Staff");

    run();

    EXPECT_TRUE(role_account(desk));
    EXPECT_TRUE(role_account(inbox));
    EXPECT_FALSE(role_account(sam));
    EXPECT_FALSE(role_account(admin_));
    EXPECT_EQ(status(desk), "active");
}

TEST_F(StaffCheck, WithoutARoleAccountUnitNobodyIsMarked) {
    const auto desk = add_user("200", "desk@example.com", "Front Desk");
    exec(std::format("UPDATE users SET role_account = true WHERE id = {}", desk));
    list("200", "desk@example.com", "Front Desk", false, false, "/Role Accounts");
    check_.emplace(db(), clock_, directory_, 300s);

    run();

    EXPECT_FALSE(role_account(desk)) << "a unit taken out of the configuration unmarks its accounts at the next run";
}

TEST_F(StaffCheck, AUserMissingFromTheListIsDisabledWhateverTheirDomain) {
    const auto own = add_user("200", "sam@example.com", "Sam Staff");
    const auto other = add_user("201", "kim@nobody-listed.example", "Kim Staff");
    run();
    EXPECT_EQ(status(own), "disabled");
    EXPECT_EQ(status(other), "disabled");
    EXPECT_EQ(status(admin_), "active");
}

TEST_F(StaffCheck, ANewUserMissingFromTheListIsDisabledAndEnabledOnceTheListHoldsThem) {
    clock_.advance(1h);
    const auto fresh = add_user("200", "new@example.com", "New Hire");
    clock_.advance(1min);

    run();
    EXPECT_EQ(status(fresh), "disabled") << "no grace for a new user (the owner)";

    list("200", "new@example.com", "New Hire");
    clock_.advance(5min);
    run();
    EXPECT_EQ(status(fresh), "active");
    EXPECT_EQ(entries("user.enable", fresh), 1);
}

TEST_F(StaffCheck, AListThatCouldNotBeReadChangesNobody) {
    const auto active = add_user("200", "sam@example.com", "Sam Staff");  // missing from the list
    const auto disabled = add_user("201", "kim@example.com", "Kim Staff", "disabled");
    list("201", "kim@example.com", "Kim Staff");  // listed active

    const std::vector<google::ApiError> failures{
        {google::ApiError::Kind::permission_denied, 403, "HTTP 403 Not Authorized to access this resource/api"},
        google::not_configured("no Workspace administrator is connected; connect one on the dashboard's status page"),
        {google::ApiError::Kind::unavailable, 500, "HTTP 500"},
    };
    for (const auto& failure : failures) {
        directory_.failure = failure;
        run();
        EXPECT_EQ(status(active), "active") << failure.message;
        EXPECT_EQ(status(disabled), "disabled") << failure.message;
        EXPECT_EQ(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'workspace'"), failure.message);
        clock_.advance(5min);
    }
    // A network failure: google::guarded makes it an error.
    directory_.failure.reset();
    directory_.on_list = [] { throw boost::system::system_error(boost::asio::error::connection_reset); };
    run();
    EXPECT_EQ(status(active), "active");
    EXPECT_EQ(status(disabled), "disabled");
    EXPECT_EQ(count("integration_status WHERE name = 'workspace' AND last_error LIKE 'network error: %'"), 1);

    EXPECT_EQ(count("audit_log WHERE actor = 'system:workspace'"), 0);
    const auto unreadable = "notification_deliveries WHERE subject = 'The staff check could not use the Workspace directory'";
    EXPECT_EQ(count(unreadable), 1) << "one notice a day";
    EXPECT_EQ(count(std::string(unreadable) + " AND body LIKE 'The staff check could not read the Workspace directory''s list%' AND "
                                              "body LIKE '%Nobody is disabled or enabled until it works again%'"),
              1);
    clock_.advance(24h);
    run();
    EXPECT_EQ(count(unreadable), 2) << "and one the next day";
}

TEST_F(StaffCheck, AListThatDoesNotHoldTheAdministratorAsAnActiveAdministratorChangesNobody) {
    const auto active = add_user("200", "sam@example.com", "Sam Staff");  // missing from every list below
    const auto disabled = add_user("201", "kim@example.com", "Kim Staff", "disabled");
    const workspace::DirectoryUser kim{.id = "201", .primary_email = "kim@example.com", .full_name = "Kim Staff"};
    const auto admin = directory_.users.front();
    auto suspended_admin = admin;
    suspended_admin.suspended = true;
    auto archived_admin = admin;
    archived_admin.archived = true;
    auto plain_admin = admin;
    plain_admin.is_delegated_admin = false;

    const std::vector<std::vector<workspace::DirectoryUser>> lists{
        {kim},                   // the administrator is not in it
        {suspended_admin, kim},  // suspended
        {archived_admin, kim},   // archived
        {plain_admin, kim},      // no administrator
        {},                      // an empty list
    };
    for (const auto& users : lists) {
        directory_.users = users;
        run();
        EXPECT_EQ(status(active), "active");
        EXPECT_EQ(status(disabled), "disabled");
        EXPECT_EQ(status(admin_), "active");
        EXPECT_EQ(value<std::string>("SELECT last_error FROM integration_status WHERE name = 'workspace'"),
                  "the directory's list does not hold the connected administrator as an active administrator");
    }
    EXPECT_EQ(count("audit_log WHERE actor = 'system:workspace'"), 0);
    EXPECT_EQ(count("notification_deliveries WHERE subject = 'The staff check could not use the Workspace directory' AND "
                    "body LIKE 'The Workspace directory''s list was read, but it does not hold the connected administrator%' AND "
                    "body LIKE '%Connect another administrator of this Workspace%' AND body LIKE '%Waiting does not help.'"),
              1);
}

TEST_F(StaffCheck, TheAdministratorIsFoundByAddressWhateverItsCaseAndAsASuperAdministrator) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    directory_.users.front().primary_email = "Admin@Example.com";
    directory_.users.front().is_delegated_admin = false;
    directory_.users.front().is_admin = true;
    list("200", "sam@example.com", "Sam Staff", false, /*archived=*/true);
    run();
    EXPECT_EQ(status(sam), "disabled");
}

TEST_F(StaffCheck, ARowFromDevelopmentSignInIsNeverJudged) {
    const auto dev = stored(std::format("INSERT INTO users (google_sub, email, name, created_at, last_login_at) VALUES "
                                        "('dev:someone@localhost', 'someone@localhost', 'Someone', '{0}', '{0}') RETURNING id",
                                        db::to_timestamptz(clock_.now())));
    run();
    EXPECT_EQ(status(dev), "active");
    EXPECT_EQ(count("audit_log WHERE action = 'user.disable'"), 0);
}

TEST_F(StaffCheck, NothingConnectedReadsNothingAndRecordsNothing) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    exec("DELETE FROM credentials WHERE name = 'workspace'");
    run();
    // A connection without an address is none either (D-100).
    exec("INSERT INTO credentials (name, ciphertext, key_id, created_at, updated_at) VALUES ('workspace', 'x', 'k', now(), now())");
    run();

    EXPECT_EQ(directory_.lists, 0);
    EXPECT_EQ(status(sam), "active");
    EXPECT_EQ(count("integration_status WHERE name = 'workspace'"), 0);
    EXPECT_EQ(all_entries(), 0);
    EXPECT_EQ(all_notices(), 0);
}

TEST_F(StaffCheck, AnotherAccountConnectedWhileTheListIsReadChangesNothing) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    list("200", "sam@example.com", "Sam Staff", /*suspended=*/true);
    const auto before = all_entries();
    directory_.on_list = [&] {
        clock_.advance(1s);
        connect("other-admin@example.com");
    };

    run();

    EXPECT_EQ(directory_.lists, 1);
    EXPECT_EQ(status(sam), "active");
    EXPECT_EQ(all_entries(), before);
    EXPECT_EQ(all_notices(), 0);
    EXPECT_EQ(count("integration_status WHERE name = 'workspace'"), 0) << "nothing is recorded";
}

TEST_F(StaffCheck, TheSchedulerAndAWorkerCarryARunAtTheInterval) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    list("200", "sam@example.com", "Sam Staff", /*suspended=*/true);
    jobs::Registry registry;
    jobs::install(registry, *check_);
    jobs::Scheduler scheduler(io_.get_executor(), queue(), registry.recurring(), {});
    jobs::Worker worker(io_.get_executor(), queue(), registry, {.id = "test-worker"});
    const auto run_all = [&] {
        await(scheduler.tick());
        while (await(worker.run_once())) {
        }
    };

    run_all();
    EXPECT_EQ(directory_.lists, 1);
    EXPECT_EQ(status(sam), "disabled");
    run_all();
    EXPECT_EQ(directory_.lists, 1) << "one run per slot";

    directory_.users.back().suspended = false;
    clock_.advance(300s);
    run_all();
    EXPECT_EQ(directory_.lists, 2);
    EXPECT_EQ(status(sam), "active");
    EXPECT_EQ(count("jobs WHERE kind = 'workspace.check_staff' AND status = 'failed'"), 0);
}

// ---- roles from the admin group (D-127) ---------------------------------------------------------

TEST_F(StaffCheck, AMemberOfTheGroupBecomesAdminWithAnEntryAndANotice) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    const auto kim = add_user("201", "kim@example.com", "Kim Staff");
    list("200", "sam@example.com", "Sam Staff");
    list("201", "kim@example.com", "Kim Staff");
    directory_.group_members = {"200"};
    with_roles();

    run();

    EXPECT_EQ(directory_.group_reads, 1);
    EXPECT_EQ(directory_.group, kGroup);
    EXPECT_EQ(role(sam), "admin");
    EXPECT_EQ(role(kim), "staff");
    EXPECT_EQ(role(admin_), "staff") << "the connected administrator is admin only through the group";
    EXPECT_EQ(role_changes(sam, "admin", "admin_group"), 1);
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.role_change' AND object_id = '{}' AND before->>'role' = 'staff'", sam)), 1);
    EXPECT_EQ(count("notification_deliveries WHERE subject = 'A staff account became an administrator: sam@example.com' AND "
                    "event_type = 'system_problem' AND link_path = '/#/status' AND body LIKE '%in the admin group admins@example.com%'"),
              1);
    EXPECT_EQ(count("audit_log WHERE action = 'user.role_change'"), 1);
}

TEST_F(StaffCheck, AMemberTakenOutOfTheGroupBecomesStaff) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    list("200", "sam@example.com", "Sam Staff");
    directory_.group_members = {"200"};
    with_roles();
    run();
    ASSERT_EQ(role(sam), "admin");

    directory_.group_members.clear();
    clock_.advance(5min);
    run();

    EXPECT_EQ(role(sam), "staff");
    EXPECT_EQ(status(sam), "active");
    EXPECT_EQ(role_changes(sam, "staff", "admin_group"), 1);
    EXPECT_EQ(count("notification_deliveries WHERE subject = 'An administrator became staff: sam@example.com' AND "
                    "body LIKE '%no longer in the admin group%'"),
              1);
}

TEST_F(StaffCheck, AMemberThroughANestedGroupCounts) {
    // Google lists a nested group's members among the group's own (includeDerivedMembership=true, order 03's
    // connector asks for it): to the engine a nested member is an id in the list like any other.
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    list("200", "sam@example.com", "Sam Staff");
    directory_.group_members = {"999", "200"};
    with_roles();
    run();
    EXPECT_EQ(role(sam), "admin");
}

TEST_F(StaffCheck, AGroupThatCouldNotBeReadChangesNoRoleButStillDisablesAndSaysSoOnceADay) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");  // admin, and no longer in the group
    const auto kim = add_user("201", "kim@example.com", "Kim Staff");  // staff, and now in the group
    const auto lee = add_user("202", "lee@example.com", "Lee Staff");  // admin, and suspended
    make_admin(sam);
    make_admin(lee);
    list("200", "sam@example.com", "Sam Staff");
    list("201", "kim@example.com", "Kim Staff");
    list("202", "lee@example.com", "Lee Staff", /*suspended=*/true);
    directory_.group_members = {"201"};
    directory_.group_failure = google::ApiError{google::ApiError::Kind::permission_denied, 403, "HTTP 403 Not Authorized"};
    with_roles();

    run();

    EXPECT_EQ(role(sam), "admin");
    EXPECT_EQ(role(kim), "staff");
    EXPECT_EQ(status(lee), "disabled") << "statuses are still checked";
    EXPECT_EQ(role(lee), "staff") << "a disable takes the role away whatever the group";
    EXPECT_EQ(role_changes(lee, "staff", "disabled"), 1);
    EXPECT_EQ(count("audit_log WHERE action = 'user.role_change'"), 1);
    EXPECT_EQ(notices("An administrator became staff: lee@example.com"), 0) << "the disable's notice names the person";
    EXPECT_EQ(notices("A staff account was disabled: lee@example.com"), 1);
    EXPECT_EQ(workspace_error(), "could not read the admin group: HTTP 403 Not Authorized");
    tx([&](pqxx::work& tx) {
        const auto workspace = repo::integration(tx, repo::kWorkspaceStatus);
        EXPECT_TRUE(workspace.last_ok_at) << "the list was used";
        EXPECT_EQ(workspace.last_ok_at, workspace.last_error_at);
    });
    const auto unreadable = "notification_deliveries WHERE subject = 'The staff check could not read the admin group'";
    EXPECT_EQ(count(std::string(unreadable) + " AND body LIKE '%HTTP 403 Not Authorized%' AND body LIKE '%initial administrator%' AND "
                                              "body LIKE '%connect it again%'"),
              1);

    clock_.advance(5min);
    run();
    EXPECT_EQ(count(unreadable), 1) << "one notice a day";
    clock_.advance(24h);
    run();
    EXPECT_EQ(count(unreadable), 2) << "and one the next day";
    EXPECT_EQ(notices("The staff check could not use the Workspace directory"), 0) << "the list's own notice is another";
}

TEST_F(StaffCheck, AnUnreadableGroupStillMakesARoleAccountStaffAndTheInitialAdminAdmin) {
    const auto desk = add_user("200", "desk@example.com", "Front Desk");  // admin, moved into the role accounts' unit
    const auto boss = add_user("201", "boss@example.com", "Boss");        // the initial admin, whose row reads staff
    const auto sam = add_user("202", "sam@example.com", "Sam Staff");     // admin through the group
    make_admin(desk);
    make_admin(sam);
    list("200", "desk@example.com", "Front Desk", false, false, "/Role Accounts");
    list("201", "boss@example.com", "Boss");
    list("202", "sam@example.com", "Sam Staff");
    directory_.group_failure = google::ApiError{google::ApiError::Kind::unavailable, 500, "HTTP 500"};
    with_roles(std::string(kGroup), "boss@example.com");

    run();

    EXPECT_EQ(role(desk), "staff") << "a role account is never admin, whatever the group (D-127 point 1)";
    EXPECT_EQ(role_changes(desk, "staff", "role_account"), 1);
    EXPECT_EQ(count("notification_deliveries WHERE subject = 'An administrator became staff: desk@example.com' AND "
                    "body LIKE '%is now a role account (PONI_DIRECTORY_ROLE_ACCOUNT_OU)%'"),
              1);
    EXPECT_EQ(role(boss), "admin") << "the initial admin is admin whatever the group says (D-127 point 4)";
    EXPECT_EQ(role_changes(boss, "admin", "initial_admin"), 1);
    EXPECT_EQ(role(sam), "admin") << "what depends on the group is left as it is";
    EXPECT_EQ(count("audit_log WHERE action = 'user.role_change'"), 2);
}

TEST_F(StaffCheck, AGroupReadThatThrowsIsAnErrorNotAFailedJob) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    make_admin(sam);
    list("200", "sam@example.com", "Sam Staff");
    with_roles();
    // The users list from the fake, and a group read that fails on the network.
    struct Throwing final : workspace::Directory {
        test::FakeDirectory& fake;
        explicit Throwing(test::FakeDirectory& fake) : fake(fake) {}
        boost::asio::awaitable<google::Result<std::vector<workspace::DirectoryUser>>> list_users() override { return fake.list_users(); }
        boost::asio::awaitable<google::Result<std::vector<std::string>>> list_group_members(std::string) override {
            throw boost::system::system_error(boost::asio::error::connection_reset);
            co_return std::vector<std::string>{};
        }
    } throwing{directory_};
    check_.emplace(db(), clock_, throwing, 300s, "/Role Accounts", std::string(kGroup), std::nullopt);

    run();

    EXPECT_EQ(role(sam), "admin");
    EXPECT_TRUE(workspace_error().starts_with("could not read the admin group: network error: ")) << workspace_error();
}

TEST_F(StaffCheck, ARunThatReadsBothListsAfterAFailedGroupReadClearsTheError) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    list("200", "sam@example.com", "Sam Staff");
    directory_.group_members = {"200"};
    directory_.group_failure = google::ApiError{google::ApiError::Kind::unavailable, 500, "HTTP 500"};
    with_roles();
    run();
    ASSERT_EQ(workspace_error(), "could not read the admin group: HTTP 500");
    ASSERT_EQ(role(sam), "staff");

    directory_.group_failure.reset();
    clock_.advance(5min);
    run();

    EXPECT_EQ(workspace_error(), "");
    EXPECT_EQ(role(sam), "admin");
}

TEST_F(StaffCheckApply, ADisableTakesTheRoleAwayWhetherTheGroupWasReadOrNot) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    const auto kim = add_user("201", "kim@example.com", "Kim Staff");
    make_admin(sam);
    make_admin(kim);
    apply({{.user_id = sam, .answer = DirectoryAnswer::suspended, .full_name = "Sam Staff", .admin_member = true}});
    apply({{.user_id = kim, .answer = DirectoryAnswer::missing}}, {.group_read = false});

    for (const auto user : {sam, kim}) {
        EXPECT_EQ(status(user), "disabled");
        EXPECT_EQ(role(user), "staff");
        EXPECT_EQ(role_changes(user, "staff", "disabled"), 1);
    }
    EXPECT_EQ(count("notification_deliveries WHERE subject LIKE 'An administrator became staff:%'"), 0);
}

TEST_F(StaffCheckApply, ARoleAccountInTheGroupStaysStaff) {
    const auto desk = add_user("200", "desk@example.com", "Front Desk");
    apply({{.user_id = desk, .answer = DirectoryAnswer::present, .full_name = "Front Desk", .role_account = true, .admin_member = true}},
          {.group = std::string(kGroup)});
    EXPECT_EQ(role(desk), "staff");
    EXPECT_EQ(count("audit_log WHERE action = 'user.role_change'"), 0);
}

TEST_F(StaffCheck, TheInitialAdminIsAdminOutsideTheGroupWhateverTheCaseUnlessARoleAccount) {
    const auto boss = add_user("200", "boss@example.com", "Boss");
    const auto sam = add_user("201", "sam@example.com", "Sam Staff");
    make_admin(sam);
    list("200", "boss@example.com", "Boss");
    list("201", "sam@example.com", "Sam Staff");
    with_roles(std::string(kGroup), "Boss@Example.com");

    run();

    EXPECT_EQ(role(boss), "admin");
    EXPECT_EQ(role_changes(boss, "admin", "initial_admin"), 1);
    EXPECT_EQ(count("notification_deliveries WHERE subject = 'A staff account became an administrator: boss@example.com' AND "
                    "body LIKE '%is the initial administrator (PONI_INITIAL_ADMIN_ACCOUNT)%'"),
              1);
    EXPECT_EQ(role(sam), "staff") << "not in the group";

    clock_.advance(5min);
    run();
    EXPECT_EQ(role(boss), "admin") << "never made staff while active";
    EXPECT_EQ(count(std::format("audit_log WHERE action = 'user.role_change' AND object_id = '{}'", boss)), 1);

    directory_.users[1].org_unit_path = "/Role Accounts";
    clock_.advance(5min);
    run();
    EXPECT_EQ(role(boss), "staff") << "a role account is never admin, the initial admin's included (D-127 point 1)";
}

TEST_F(StaffCheck, WithoutAGroupNobodyButTheInitialAdminIsAdminAndNoGroupIsRead) {
    const auto boss = add_user("200", "boss@example.com", "Boss");
    const auto sam = add_user("201", "sam@example.com", "Sam Staff");
    make_admin(sam);
    list("200", "boss@example.com", "Boss");
    list("201", "sam@example.com", "Sam Staff");
    directory_.group_members = {"201"};
    with_roles(std::nullopt, "boss@example.com");

    run();

    EXPECT_EQ(directory_.group_reads, 0);
    EXPECT_EQ(role(boss), "admin");
    EXPECT_EQ(role(sam), "staff");
    EXPECT_EQ(workspace_error(), "");
}

TEST_F(StaffCheck, AListThatCannotBeUsedReadsNoGroupAndChangesNoRole) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    make_admin(sam);
    directory_.users = {{.id = "200", .primary_email = "sam@example.com", .full_name = "Sam Staff"}};  // without the administrator
    directory_.group_members = {};
    with_roles();

    run();
    directory_.failure = google::ApiError{google::ApiError::Kind::unavailable, 500, "HTTP 500"};
    clock_.advance(5min);
    run();

    EXPECT_EQ(directory_.group_reads, 0);
    EXPECT_EQ(role(sam), "admin");
    EXPECT_EQ(status(sam), "active");
}

TEST_F(StaffCheck, AStaleRunChangesNoRole) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    list("200", "sam@example.com", "Sam Staff");
    directory_.group_members = {"200"};
    directory_.on_list = [&] {
        clock_.advance(1s);
        connect("other-admin@example.com");
    };
    with_roles();

    run();

    EXPECT_EQ(role(sam), "staff");
    EXPECT_EQ(count("audit_log WHERE action = 'user.role_change'"), 0);
    EXPECT_EQ(all_notices(), 0);
}

TEST_F(StaffCheck, ARowFromDevelopmentSignInKeepsItsRole) {
    const auto dev = stored(std::format("INSERT INTO users (google_sub, email, name, role, created_at, last_login_at) VALUES "
                                        "('dev:someone@localhost', 'someone@localhost', 'Someone', 'admin', '{0}', '{0}') RETURNING id",
                                        db::to_timestamptz(clock_.now())));
    with_roles();
    run();
    EXPECT_EQ(role(dev), "admin");
    EXPECT_EQ(count("audit_log WHERE action = 'user.role_change'"), 0);
}

TEST_F(StaffCheckApply, TheSameRoleFindingsTwiceWriteOneEntry) {
    const auto sam = add_user("200", "sam@example.com", "Sam Staff");
    const std::vector<repo::StaffFinding> findings{{.user_id = sam, .answer = DirectoryAnswer::present, .full_name = "Sam Staff", .admin_member = true}};
    const repo::RoleRule rule{.group = std::string(kGroup)};
    apply(findings, rule);
    apply(findings, rule);
    EXPECT_EQ(role(sam), "admin");
    EXPECT_EQ(count("audit_log WHERE action = 'user.role_change'"), 1);
    EXPECT_EQ(notices("A staff account became an administrator: sam@example.com"), 1);
}
