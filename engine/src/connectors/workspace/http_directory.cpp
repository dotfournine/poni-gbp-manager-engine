#include "connectors/workspace/directory.hpp"

#include "core/json.hpp"
#include "core/text.hpp"
#include "http/client.hpp"

#include <boost/describe/class.hpp>

#include <optional>
#include <string>
#include <unordered_set>
#include <utility>

namespace poni::workspace {

namespace asio = boost::asio;
using google::invalid_response;

namespace {

// A page holds at most 500 users (the API's maximum); 20 pages are 10,000
// users, far beyond this account, and a server that always answers a token
// cannot hold the read forever.
constexpr int kMaxPages = 20;
constexpr std::string_view kOrigin = "https://admin.googleapis.com";
constexpr std::string_view kFirstQuery = "customer=my_customer&maxResults=500";
// 200 is the members list's maximum; derived, so a member of a group inside the group is named too.
constexpr std::string_view kMembersQuery = "includeDerivedMembership=true&maxResults=200";

// One entry of `users`, in Google's names. Google leaves out a flag that is false.
struct GoogleName {
    std::optional<std::string> fullName;
};
BOOST_DESCRIBE_STRUCT(GoogleName, (), (fullName))

struct GoogleUser {
    std::string id;
    std::string primaryEmail;
    std::optional<GoogleName> name;
    std::optional<bool> suspended;
    std::optional<bool> archived;
    std::optional<bool> isAdmin;
    std::optional<bool> isDelegatedAdmin;
    std::optional<std::string> orgUnitPath;
};
BOOST_DESCRIBE_STRUCT(GoogleUser, (), (id, primaryEmail, name, suspended, archived, isAdmin, isDelegatedAdmin, orgUnitPath))

// One entry of `members`. `type` is USER, GROUP, CUSTOMER or EXTERNAL.
struct GoogleMember {
    std::optional<std::string> id;
    std::optional<std::string> type;
};
BOOST_DESCRIBE_STRUCT(GoogleMember, (), (id, type))

// Nothing if the entry is no user: no id or address, or an id that is not
// one of Google's (the id is what a sign-in's `sub` is compared with).
std::optional<DirectoryUser> parse_user(const boost::json::value& entry) {
    auto user = core::from_json<GoogleUser>(entry);
    if (!user || user->id.empty() || user->primaryEmail.empty() || !http::is_plain_id(user->id)) return std::nullopt;
    return DirectoryUser{
        .id = std::move(user->id),
        .primary_email = std::move(user->primaryEmail),
        .full_name = user->name ? user->name->fullName.value_or("") : "",
        .suspended = user->suspended.value_or(false),
        .archived = user->archived.value_or(false),
        .is_admin = user->isAdmin.value_or(false),
        .is_delegated_admin = user->isDelegatedAdmin.value_or(false),
        .org_unit_path = user->orgUnitPath.value_or(""),
    };
}

// The address of one page, written as the outbound rule takes it: the token
// encoded by hand, because params().append leaves characters unencoded.
boost::urls::url page_url(boost::urls::url url, std::string_view first_query, const std::optional<std::string>& page_token) {
    std::string query(first_query);
    if (page_token) query += "&pageToken=" + http::form_encode(*page_token);
    url.set_encoded_query(query);
    return url;
}

}  // namespace

bool in_unit(std::string_view org_unit_path, std::string_view unit) {
    const auto path = text::ascii_lower(org_unit_path);
    const auto top = text::ascii_lower(unit);
    return path == top || path.starts_with(top + "/");
}

asio::awaitable<google::Result<std::vector<DirectoryUser>>> HttpDirectory::list_users() {
    std::vector<DirectoryUser> all;
    std::unordered_set<std::string> seen;
    std::optional<std::string> page_token;
    for (int page_number = 0; page_number < kMaxPages; ++page_number) {
        http::ClientRequest request;
        request.url = page_url(google::url(kOrigin, {"admin", "directory", "v1", "users"}), kFirstQuery, page_token);
        const auto page = co_await google::fetch_json(api_, kDirectoryApi, std::move(request));
        if (!page) co_return std::unexpected(page.error());
        if (const auto* entries = google::array_member(*page, "users")) {
            for (const auto& entry : *entries) {
                auto user = parse_user(entry);
                if (!user) co_return std::unexpected(invalid_response("the directory's list could not be read"));
                if (!seen.insert(user->id).second) co_return std::unexpected(invalid_response("the directory's list names a user twice"));
                all.push_back(std::move(*user));
            }
        }
        page_token = google::next_page_token(*page);
        if (!page_token) co_return all;
    }
    co_return std::unexpected(invalid_response("the directory's list does not end"));
}

asio::awaitable<google::Result<std::vector<std::string>>> HttpDirectory::list_group_members(std::string group) {
    constexpr std::string_view unreadable = "the group's member list could not be read";
    std::vector<std::string> ids;
    std::unordered_set<std::string> seen;
    std::optional<std::string> page_token;
    for (int page_number = 0; page_number < kMaxPages; ++page_number) {
        http::ClientRequest request;
        request.url = page_url(google::url(kOrigin, {"admin", "directory", "v1", "groups", group, "members"}), kMembersQuery, page_token);
        const auto page = co_await google::fetch_json(api_, kDirectoryApi, std::move(request));
        if (!page) co_return std::unexpected(page.error());
        // array_member and next_page_token read a member of the wrong type as absent. An empty group is a valid
        // answer, so a malformed page must not pass as "no members" or as the last page.
        const auto* object = page->if_object();
        const auto* listed = object ? object->if_contains("members") : nullptr;
        const auto* token = object ? object->if_contains("nextPageToken") : nullptr;
        if (!object || (listed && !listed->is_array()) || (token && !token->is_string())) {
            co_return std::unexpected(invalid_response(std::string(unreadable)));
        }
        if (const auto* entries = google::array_member(*page, "members")) {
            for (const auto& entry : *entries) {
                auto member = core::from_json<GoogleMember>(entry);
                // An entry without a type is not one Google documents: no list rather than a guess.
                if (!member || !member->type) co_return std::unexpected(invalid_response(std::string(unreadable)));
                if (*member->type != "USER") continue;
                if (!member->id || !http::is_plain_id(*member->id)) co_return std::unexpected(invalid_response(std::string(unreadable)));
                // The derived list may name a person twice (directly and through a group inside it).
                if (seen.insert(*member->id).second) ids.push_back(std::move(*member->id));
            }
        }
        page_token = google::next_page_token(*page);
        if (!page_token) co_return ids;
    }
    co_return std::unexpected(invalid_response("the group's member list does not end"));
}

}  // namespace poni::workspace
