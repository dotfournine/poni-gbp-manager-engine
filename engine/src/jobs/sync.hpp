// The read-only mirror: location discovery and review sync.
//
// Reviews reach the store by three paths that all end in repo::apply_review,
// so running any of them twice changes nothing:
//
//   poll           every minute: one batchGetReviews call per account covers
//                  every location whose poll is due, newest first, and stops
//                  at the first page that holds nothing new. The main path.
//   full sync      per location, when it is switched on and then every hour or
//                  so: lists every review, then checks our store against the
//                  list. Catches what the poll can't see (a reply added outside
//                  the system doesn't move a review's updateTime) and reviews
//                  that vanished.
//   notification   a Pub/Sub message names a review; it is fetched under the
//                  location's stored account and stored. A second source: a
//                  notification can take 15 minutes.
//
// A review is marked removed only when Google answers NOT_FOUND for that
// review (D-037); the sync marks it only after the location's own list loaded
// without it, so a notification's NOT_FOUND queues a full sync instead.
#pragma once

#include "connectors/gbp/reader.hpp"
#include "connectors/google/places.hpp"
#include "connectors/pubsub/subscriber.hpp"
#include "core/clock.hpp"
#include "db/database.hpp"
#include "db/repo_catalog.hpp"
#include "db/repo_reviews.hpp"
#include "jobs/queue.hpp"
#include "jobs/registry.hpp"

#include <boost/asio/awaitable.hpp>

#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace poni::jobs {

inline constexpr std::string_view kPollReviewsKind = "reviews.poll";
inline constexpr std::string_view kFullSyncKind = repo::kFullSyncKind;
inline constexpr std::string_view kIngestNotificationKind = "reviews.ingest_notification";
inline constexpr std::string_view kPullNotificationsKind = "notifications.pull";

struct SyncOptions {
    std::chrono::seconds discovery_interval{900};
    // How often the poll job runs; it polls the locations that are due
    // (locations.next_review_poll_at).
    std::chrono::seconds poll_tick{60};
    // How long after its last poll, or its last failed poll, a location is due again (D-037 point 5).
    std::chrono::seconds review_poll_interval{120};
    std::chrono::seconds full_sync_interval{3600};
    std::chrono::seconds notification_pull_interval{30};
};

class Sync {
public:
    Sync(db::Database& db, const core::Clock& clock, gbp::Reader& reader, google::PlaceTimeZones& places, JobQueue& queue,
         SyncOptions options)
        : db_(db), clock_(clock), reader_(reader), places_(places), queue_(queue), options_(options) {}

    // Lists every account and location and stores the result. A location
    // that is new gets its time zone from Google Places first (D-109); one
    // that is not on Google Maps yet is left out until it is. Google errors,
    // and any failure to read a new location's zone, are recorded for the
    // status page and apply nothing, not thrown: the next run retries.
    boost::asio::awaitable<void> discover_locations();

    // Enqueues full syncs that are due, then polls the locations that are due.
    boost::asio::awaitable<void> poll_reviews();

    // Throws when Google can't be read, so the job is retried with backoff.
    boost::asio::awaitable<void> full_sync(std::int64_t location_id);

    // Fetches the review a notification named, under the location's stored account.
    // NOT_FOUND marks nothing: it queues the location's full sync, which decides.
    boost::asio::awaitable<void> ingest_notification(std::string review_name);

    // Pulls waiting notifications, enqueues one ingest job per review
    // message, then acknowledges. Errors are recorded, not thrown.
    boost::asio::awaitable<void> pull_notifications(pubsub::Subscriber& subscriber);

    const SyncOptions& options() const { return options_; }

private:
    // A sync stored a new or changed review: enqueues the pipeline's sweep
    // (reviews.analyze_pending), so the analysis doesn't wait for its next minute;
    // at most once a minute, however many syncs store something in it.
    boost::asio::awaitable<void> reviews_changed();

    // Enqueues the location's full sync, keyed on the time it falls due (`due`, as
    // repo::DueFullSync has it): no second job while one for that time is waiting.
    boost::asio::awaitable<void> enqueue_full_sync(std::int64_t location_id, std::string due);

    // One batch: locations of one account, polled with one call per page.
    boost::asio::awaitable<void> poll_batch(std::vector<repo::SyncLocation> locations);

    // Gives each new location of `seen` its time zone, and moves the new ones
    // without a place id to `deferred`. Nothing on a failure, which names the location.
    boost::asio::awaitable<std::optional<std::string>> resolve_time_zones(std::vector<repo::SeenLocation>& seen,
                                                                          std::vector<repo::SeenLocation>& deferred);

    db::Database& db_;
    const core::Clock& clock_;
    gbp::Reader& reader_;
    google::PlaceTimeZones& places_;
    JobQueue& queue_;
    SyncOptions options_;
    // The zones Places gave, by place id (D-109 point 4): a run that failed
    // does not ask again for the ones it had. Touched only on the io_context.
    std::map<std::string, std::string> zones_;
};

// `subscriber` may be null: Pub/Sub is then off and only polling runs.
void install(Registry& registry, Sync& sync, pubsub::Subscriber* subscriber);

}  // namespace poni::jobs
