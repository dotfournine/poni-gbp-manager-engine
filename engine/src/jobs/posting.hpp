// Posting, approved by a person or decided by the policy (architecture 4.1,
// step 4): the only code that writes a reply to Google. The rules are in
// db/repo_posting.hpp (D-062, D-069).
//
//   replies.post      one approved or scheduled draft: reads the review from
//                     Google again, claims it, sends one PUT.
//   replies.confirm   every minute: reads the reviews that have an open
//                     post and settles each one.
#pragma once

#include "connectors/gbp/reader.hpp"
#include "connectors/gbp/writer.hpp"
#include "core/clock.hpp"
#include "db/database.hpp"
#include "jobs/registry.hpp"

#include <boost/asio/awaitable.hpp>

#include <chrono>
#include <cstdint>
#include <string_view>
#include <vector>

namespace poni::jobs {

inline constexpr std::string_view kConfirmPostsKind = "replies.confirm";

// How often open posts are looked at.
inline constexpr std::chrono::seconds kConfirmPostsTick{60};
// An approved draft whose job vanished returns to the queue after this long.
inline constexpr std::chrono::seconds kOrphanedApprovalAfter{15 * 60};

struct PostingOptions {
    // How long a sent reply may stay invisible on Google before the engine
    // gives up waiting.
    std::chrono::seconds confirm_window{30 * 60};
};

class ReplyPoster {
public:
    ReplyPoster(db::Database& db, const core::Clock& clock, gbp::Reader& reader, gbp::ReplyWriter& writer, PostingOptions options)
        : db_(db), clock_(clock), reader_(reader), writer_(writer), options_(options) {}

    // Posts the draft if it is approved and everything still holds. Throws
    // to be retried only when nothing was sent.
    boost::asio::awaitable<void> post(std::int64_t draft_id, bool last_attempt);

    // Settles open posts by reading their reviews; expires the ones whose
    // window has ended. Returns how many posts were still open afterwards.
    boost::asio::awaitable<std::size_t> confirm();

    const PostingOptions& options() const { return options_; }

private:
    db::Database& db_;
    const core::Clock& clock_;
    gbp::Reader& reader_;
    gbp::ReplyWriter& writer_;
    PostingOptions options_;
};

void install(Registry& registry, ReplyPoster& poster);

}  // namespace poni::jobs
