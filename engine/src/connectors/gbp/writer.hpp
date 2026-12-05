// Google Business Profile, write side for reviews: one call wide on purpose,
// the reply to a review (D-042 point 1). Local posts have their own (local_posts.hpp).
//
// Google keeps one reply per review, so putting a reply on a review that
// has one replaces it. Callers must have checked what is there first
// (jobs/posting.hpp).
#pragma once

#include "connectors/gbp/reader.hpp"

#include <boost/asio/awaitable.hpp>

#include <string>

namespace poni::gbp {

class ReplyWriter {
public:
    virtual ~ReplyWriter() = default;

    // PUT .../reviews/{id}/reply. A 5xx (`unavailable` with Google's status)
    // or a transport failure (a throw) leaves the outcome unknown: never treat
    // it as "not posted" and never send it again (D-062). Status 0: no PUT
    // went out, for want of a token (google::send).
    virtual boost::asio::awaitable<Result<ReviewReply>> put_reply(ReviewName name, std::string comment) = 0;
};

class HttpReplyWriter final : public ReplyWriter {
public:
    explicit HttpReplyWriter(google::Api api) : api_(api) {}

    boost::asio::awaitable<Result<ReviewReply>> put_reply(ReviewName name, std::string comment) override;

private:
    google::Api api_;
};

}  // namespace poni::gbp
