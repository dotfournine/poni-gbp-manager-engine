// The staff check (D-106 points 4 to 7): every few minutes the Workspace
// directory's list of users decides who may use the engine.
//
// A run reads the staff first, then the list once, every page, through the
// Workspace administrator's connection. It judges nobody unless the list was
// read whole and holds the connected administrator as an active
// administrator; then a staff member with a Google id whom the list does not
// show as active is disabled, and a disabled one it holds active is enabled
// (repo::apply_staff_check, the only writer of users.status). Once the list
// can be used, the same run reads the admin group's members, when a group is
// set, and the roles follow them and the initial admin (D-127). Its requests
// are the connector's GETs: nothing is written at Google.
#pragma once

#include "connectors/workspace/directory.hpp"
#include "core/clock.hpp"
#include "db/database.hpp"
#include "jobs/registry.hpp"

#include <boost/asio/awaitable.hpp>

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

namespace poni::jobs {

inline constexpr std::string_view kStaffCheckKind = "workspace.check_staff";

class StaffCheck {
public:
    // `role_account_unit`: PONI_DIRECTORY_ROLE_ACCOUNT_OU, the unit whose accounts are marked as role accounts (D-106).
    // `admin_group` and `initial_admin`: PONI_DIRECTORY_ADMIN_GROUP and PONI_INITIAL_ADMIN_ACCOUNT (D-127).
    StaffCheck(db::Database& db, const core::Clock& clock, workspace::Directory& directory, std::chrono::seconds interval,
               std::optional<std::string> role_account_unit = std::nullopt, std::optional<std::string> admin_group = std::nullopt,
               std::optional<std::string> initial_admin = std::nullopt)
        : db_(db),
          clock_(clock),
          directory_(directory),
          interval_(interval),
          role_account_unit_(std::move(role_account_unit)),
          admin_group_(std::move(admin_group)),
          initial_admin_(std::move(initial_admin)) {}

    // One run. Nothing connected: nothing is read or recorded. A list that
    // could not be used is recorded for the status page and changes nobody.
    boost::asio::awaitable<void> run();

    std::chrono::seconds interval() const { return interval_; }

private:
    db::Database& db_;
    const core::Clock& clock_;
    workspace::Directory& directory_;
    std::chrono::seconds interval_;
    std::optional<std::string> role_account_unit_;
    std::optional<std::string> admin_group_;
    std::optional<std::string> initial_admin_;
};

// One attempt per slot, as the other polling jobs: the next run repeats it.
void install(Registry& registry, StaffCheck& check);

}  // namespace poni::jobs
