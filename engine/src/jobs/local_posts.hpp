// Local posts (FR-14, D-088): the jobs that send a post to Google and read a
// location's posts from it. With jobs/posting.hpp this is the only code
// that changes anything on a Google Business Profile.
//
//   local_posts.publish   one approved post: claims it, sends one create
//                         (D-088 points 3 and 6).
//   local_posts.remove    one post a person asked to remove: reads it under
//                         the address it will delete, then sends one DELETE
//                         (D-088 point 7).
//   local_posts.edit      one approved edit of a post at Google: claims it,
//                         reads the post, sends one PATCH (D-099).
//   local_posts.sync      one location: lists its posts at Google, stores
//                         them, settles sends of unknown outcome (D-088
//                         point 8).
//   local_posts.sync_due  every few minutes: enqueues the syncs that are due,
//                         and gives back approvals, edits and removal
//                         requests whose job is gone.
//
// An outcome that can't be known is treated as possibly sent, and nothing
// here sends a create or a PATCH again: the sync settles a create by reading,
// and an edit goes back to the person as not confirmed.
#pragma once

#include "connectors/gbp/local_posts.hpp"
#include "core/clock.hpp"
#include "db/database.hpp"
#include "db/repo_local_posts.hpp"
#include "jobs/queue.hpp"
#include "jobs/registry.hpp"

#include <boost/asio/awaitable.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace poni::jobs {

inline constexpr std::string_view kSyncDueLocalPostsKind = "local_posts.sync_due";

// What one read of a post for a person came to (D-114 point 3).
struct OnePostRead {
    std::optional<gbp::LocalPost> post;  // Google has it, under the name asked for
    bool gone = false;                   // a get answered NOT_FOUND and the location's list, read under the same ids, loaded without it
    std::string error;                   // anything else: nothing is proven
};

struct LocalPostOptions {
    // The public bucket's address, from which Google fetches a post's photo.
    std::string media_base;
};

class LocalPosts {
public:
    LocalPosts(db::Database& db, const core::Clock& clock, gbp::LocalPostReader& reader, gbp::LocalPostWriter& writer, JobQueue& queue,
               LocalPostOptions options)
        : db_(db), clock_(clock), reader_(reader), writer_(writer), queue_(queue), options_(std::move(options)) {}

    // Sends the post if a person approved it and everything still holds.
    // Throws to be run again only when Google refused before creating anything.
    boost::asio::awaitable<void> publish(std::int64_t local_post_id, bool last_attempt);

    // Deletes the post at Google if a person asked for it. Throws to be run
    // again when Google could not be reached: a delete is safe to repeat.
    boost::asio::awaitable<void> remove(std::int64_t local_post_id, bool last_attempt);

    // Sends the post's approved edit to Google, once, if everything still
    // holds. Throws to be run again only when nothing was sent, or Google
    // refused before changing anything.
    boost::asio::awaitable<void> edit(std::int64_t local_post_id, bool last_attempt);

    // Reads the location's posts and stores them. Does nothing for a
    // location that is not synced. Throws when Google could not be read, so
    // the job runs again; the error is kept on the location meanwhile.
    boost::asio::awaitable<repo::LocalPostsSyncOutcome> sync(std::int64_t location_id);

    // Reads one post now for a person, as `remove` reads before it deletes (D-114 point 3). Writes
    // nothing; never throws for Google's answers.
    boost::asio::awaitable<OnePostRead> read_one(gbp::LocalPostName name);

    // Enqueues a sync for each location that is due, and gives back
    // approvals, edits and removal requests whose job is gone. Returns how
    // many syncs were enqueued.
    boost::asio::awaitable<std::size_t> enqueue_due();

    const LocalPostOptions& options() const { return options_; }

private:
    db::Database& db_;
    const core::Clock& clock_;
    gbp::LocalPostReader& reader_;
    gbp::LocalPostWriter& writer_;
    JobQueue& queue_;
    LocalPostOptions options_;
};

// Against the Google mock, which has no posts, nothing recurs (D-088 point 13).
void install(Registry& registry, LocalPosts& local_posts, bool google_mock);

}  // namespace poni::jobs
