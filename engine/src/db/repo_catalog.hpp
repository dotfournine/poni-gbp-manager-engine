// Clients, locations, the audit log and the system status, as the API reads
// and changes them, plus what location discovery writes. Blocking calls on a
// transaction the caller owns: run them through Database::run.
#pragma once

#include "connectors/gbp/reader.hpp"
#include "core/body.hpp"
#include "core/clock.hpp"
#include "db/audit.hpp"
#include "db/failure.hpp"
#include "db/sql.hpp"
#include "domain/models.hpp"

#include <array>
#include <boost/describe/class.hpp>
#include <boost/json/object.hpp>
#include <pqxx/pqxx>

#include <optional>
#include <set>
#include <string>
#include <vector>

namespace poni::repo {

// ---- clients -------------------------------------------------------------------

struct ClientFilter {
    std::optional<bool> archived;
    std::string q;  // part of the name
    db::Page page;
};

// The bodies of POST /api/clients and PATCH /api/clients/{id}, member for member.
struct NewClient {
    std::string name;
    std::string contact_name;
    std::string email;
    std::optional<std::vector<std::string>> additional_emails;
    std::string account_manager_email;
    std::optional<std::string> notes;
};
BOOST_DESCRIBE_STRUCT(NewClient, (), (name, contact_name, email, additional_emails, account_manager_email, notes))

// A client's account manager as the Workspace directory names them; the route finds them there (D-102 point 12).
struct AccountManager {
    std::string email;
    std::string name;
};

struct ClientPatch {
    std::optional<std::string> name;
    std::optional<std::string> contact_name;
    std::optional<std::string> email;
    std::optional<std::vector<std::string>> additional_emails;
    std::optional<std::string> account_manager_email;
    std::optional<std::string> notes;
    std::optional<bool> archived;
};
BOOST_DESCRIBE_STRUCT(ClientPatch, (), (name, contact_name, email, additional_emails, account_manager_email, notes, archived))

model::ClientList list_clients(pqxx::transaction_base& tx, const ClientFilter& filter);
std::optional<model::Client> get_client(pqxx::transaction_base& tx, std::int64_t id);
// `manager` is the directory's entry for the body's account_manager_email; in an update, nothing when the body names none.
Result<model::Client> create_client(pqxx::transaction_base& tx, audit::Writer& audit, const NewClient& client, const AccountManager& manager);
Result<model::Client> update_client(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t id, const ClientPatch& patch,
                                    const std::optional<AccountManager>& manager = std::nullopt);
// What PATCH /api/clients/{id} can set, in ClientPatch's order, with the client's values: what its ETag covers (D-108).
boost::json::object editable(const model::Client& client);
// Locks the client's row (FOR UPDATE) and gives the ETag of what it holds, for Api::change_if_match.
Result<std::string> current_client_etag(pqxx::transaction_base& tx, std::int64_t id);
// Removes a client, archived or not. Its locations are unlinked through
// update_location and nothing else about them changes (D-102); the entry
// keeps what the client was.
Result<void> delete_client(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t id);

// ---- locations -----------------------------------------------------------------

// The values of Location::auto_reply.state.
inline constexpr std::array<std::string_view, 3> kAutoReplyStates{"off", "on", "paused"};

struct LocationFilter {
    std::optional<std::int64_t> client_id;
    std::optional<bool> enabled;
    std::optional<std::string> auto_reply;  // one of kAutoReplyStates
    std::optional<std::string> go_live_status;  // one of domain::kGoLiveStatuses
    std::string q;  // part of the title
    db::Page page;
};

// The body of PATCH /api/locations/{id}, member for member.
struct LocationPatch {
    // The client to group the location under; null unlinks.
    core::Nullable<std::int64_t> client_id;
    // Whether the engine works on the location (D-102).
    std::optional<bool> enabled;
    // The key of an industry in the knowledge base; null for none.
    core::Nullable<std::string> industry_key;
    // The day analysis starts from, "YYYY-MM-DD"; null for every review.
    core::Nullable<std::string> analyze_from;
    // The location's kill switch for posting.
    std::optional<bool> posting_enabled;
};
BOOST_DESCRIBE_STRUCT(LocationPatch, (),
                      (client_id, enabled, industry_key, analyze_from, posting_enabled))

// `now`: the end of the window auto_reply.posted_last_24h counts.
model::LocationList list_locations(pqxx::transaction_base& tx, const LocationFilter& filter, core::TimePoint now);
std::optional<model::Location> get_location(pqxx::transaction_base& tx, std::int64_t id, core::TimePoint now);
// The one place that changes locations.client_id. The link is bookkeeping
// and changes nothing else about the location (D-102). Switching the
// location on needs access to it and makes its reviews due for a full sync
// at once; switching it off switches its auto reply off (D-102 point 2).
Result<model::Location> update_location(pqxx::transaction_base& tx, audit::Writer& audit, std::int64_t id, const LocationPatch& patch);
// What PATCH /api/locations/{id} can set, in LocationPatch's order, with the location's values: what its ETag
// covers (D-108). Nothing a discovery, a poll or a pause writes is in it.
boost::json::object editable(const model::Location& location);
// Locks the location's row (FOR UPDATE, the lock update_location takes) and gives the ETag of what it holds.
Result<std::string> current_location_etag(pqxx::transaction_base& tx, std::int64_t id);

// ---- location discovery --------------------------------------------------------

struct SeenLocation {
    std::string account_id;
    gbp::Location location;
    // A new location's IANA zone, read from Google Places (D-109); nothing for a known one.
    std::optional<std::string> time_zone = std::nullopt;
};

struct DiscoveryOutcome {
    int seen = 0;
    int created = 0;
    int restored = 0;
    int lost = 0;
};


// The job that lists every location under every account (jobs/sync.hpp runs it).
inline constexpr std::string_view kDiscoverLocationsKind = "locations.discover";

// "Look for new locations": queues one discovery, now, for the person who asked.
void request_discovery(pqxx::transaction_base& tx, audit::Writer& audit);

// Stores the complete result of one discovery: every location under every
// account. New locations are added, known ones refreshed, and an active
// location missing from two complete discoveries in a row is marked lost.
// New, lost and restored locations get an audit entry. Call this only with a
// complete listing: a partial one would count locations as missing. A location
// listed under two accounts is applied once, under the account it has if that
// is among them, else the first listed.
// A new location is inserted with its `time_zone`, which it must have.
// `deferred` are the new locations Google lists that are not on Google Maps
// yet (no place id, D-109 point 6): they are not rows and not counted as seen,
// and each gets one `location.discovery_deferred` entry, the first time only.
DiscoveryOutcome apply_discovery(pqxx::transaction_base& tx, const std::vector<SeenLocation>& seen,
                                 const std::vector<SeenLocation>& deferred, core::TimePoint now);

// Which of these Google location ids are rows already.
std::set<std::string> known_location_ids(pqxx::transaction_base& tx, const std::vector<std::string>& ids);

// ---- audit log and status ------------------------------------------------------

struct AuditFilter {
    std::string action;
    std::string object_type;
    std::string object_id;
    std::string actor;  // part of the actor label
    std::optional<std::int64_t> location_id;
    db::Page page;
    // The reader's role and locations (D-127 point 9): an admin reads every entry; anyone else only the entries that
    // name a location (one of `visible_locations`, when set) and those about a client, whatever the filters above say.
    bool admin = false;
    std::optional<std::vector<std::int64_t>> visible_locations;
};

model::AuditList list_audit(pqxx::transaction_base& tx, const AuditFilter& filter);

// Everything on the system status page except `version` and `pubsub.enabled`.
model::SystemStatus system_status(pqxx::transaction_base& tx, core::TimePoint now);

}  // namespace poni::repo
