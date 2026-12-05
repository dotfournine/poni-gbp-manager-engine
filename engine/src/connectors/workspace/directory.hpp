// The Workspace directory, read-only: the list of the account's users and the
// list of the admin group's members, a GET each and nothing else (D-106, D-127).
//
// The list holds suspended and archived users too, each with its flag, and
// each user's organizational unit; what each means is the caller's to decide. A list that could not be read whole
// is an error, never a shorter list.
#pragma once

#include "connectors/google/auth.hpp"

#include <boost/asio/awaitable.hpp>

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace poni::workspace {

// Rate limiter key. Google's quota is 2,400 requests a minute; the engine reads one list every few minutes,
// and one more when an account is connected or a person searches or picks someone.
inline constexpr std::string_view kDirectoryApi = "workspace.directory";

// Whether an organizational unit's path is `unit` or a unit under it, regardless of case: Google keeps no two units
// whose names differ only in case. `unit` is a full path such as "/Role Accounts", never "/" (load_config's check).
bool in_unit(std::string_view org_unit_path, std::string_view unit);

// What the directory says about one person.
struct DirectoryUser {
    std::string id;  // the Directory id: the `sub` of that person's sign-in (D-106 point 2)
    std::string primary_email;
    std::string full_name;  // empty when Google names none
    bool suspended = false;
    bool archived = false;
    bool is_admin = false;            // Google's isAdmin: a super administrator
    bool is_delegated_admin = false;  // Google's isDelegatedAdmin: an administrator with a role
    std::string org_unit_path;        // Google's orgUnitPath, "/" for the top; empty when Google names none

    // In the unit that holds the Workspace's role accounts (PONI_DIRECTORY_ROLE_ACCOUNT_OU), or in one under it: a
    // shared mailbox or the like, never offered or taken as an escalation's assignee (D-106). Nobody without that unit.
    bool role_account(const std::optional<std::string>& role_account_unit) const {
        return role_account_unit && in_unit(org_unit_path, *role_account_unit);
    }
};

class Directory {
public:
    virtual ~Directory() = default;
    // Every user of the administrator's Workspace account, all pages, or an error: never a part of the list.
    virtual boost::asio::awaitable<google::Result<std::vector<DirectoryUser>>> list_users() = 0;
    // The Directory ids of the users who are members of `group` (its address), directly or through a group inside it,
    // each once, all pages, or an error: never a part of the list. Other members (a group, a whole customer) are left
    // out. A member's status is not read: whether that person may sign in is the users list's to say.
    virtual boost::asio::awaitable<google::Result<std::vector<std::string>>> list_group_members(std::string group) = 0;
};

// The Admin SDK's Directory API. A transport failure throws: the caller
// wraps the read in google::guarded.
class HttpDirectory final : public Directory {
public:
    explicit HttpDirectory(google::Api api) : api_(api) {}

    boost::asio::awaitable<google::Result<std::vector<DirectoryUser>>> list_users() override;
    boost::asio::awaitable<google::Result<std::vector<std::string>>> list_group_members(std::string group) override;

private:
    google::Api api_;
};

}  // namespace poni::workspace
