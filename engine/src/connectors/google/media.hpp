// One photo of a local post from Google's media host (D-114): a GET of
// https://lh<n>.googleusercontent.com/p/<id>=s0, the full size of the
// address a read of the post gives, for a copy of a post made at Google.
//
// The second Google call that does not go through google::send, after the
// Places time-zone read: it carries no token and no key at all, because the
// media host serves a post's photo to anyone who has its address. The body is
// read into a nameless file on disk, never into memory, and reading stops at
// the caller's cap. The address is never in a log line or a detail.
#pragma once

#include "core/mapped_file.hpp"
#include "core/rate_limiter.hpp"
#include "http/client.hpp"

#include <boost/asio/awaitable.hpp>
#include <boost/url/url.hpp>

#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

namespace poni::google {

// Rate limiter key.
inline constexpr std::string_view kMediaApi = "google.media";

// The address the engine downloads a photo of a post from, built from Google's
// address of it as a read of the post gives it (`google_media[].url`): only
// https://lh<n>.googleusercontent.com/p/<plain id>, which becomes the same with
// "=s0" appended (the full size). Nothing for any other address.
std::optional<boost::urls::url> media_download_url(std::string_view google_url);

// What one download came to.
struct MediaDownload {
    enum class Outcome {
        downloaded,   // a 2xx: the bytes are in `file`, not yet checked as a photo
        gone,         // 403, 404, 410 or a redirect (3xx): Google does not serve it here
        not_allowed,  // the address is not one the engine downloads from: nothing was sent
        too_large,    // the body was longer than the cap: reading stopped
        failed,       // a timeout, a dropped connection, a 429, a 5xx or any other status: may pass
    };
    Outcome outcome = Outcome::failed;
    std::shared_ptr<const core::MappedFile> file;  // only for `downloaded`
    std::string detail;  // for logs and reasons: the HTTP status or the network error, never the address
};

class MediaDownloader {
public:
    virtual ~MediaDownloader() = default;
    // Throws nothing: every failure is an outcome.
    virtual boost::asio::awaitable<MediaDownload> download(std::string google_url, std::size_t max_bytes) = 0;
};

// Through the outbound client, with a slot of its own (kMediaApi) and
// 15 seconds for each stage of the exchange.
class HttpMediaDownloader final : public MediaDownloader {
public:
    HttpMediaDownloader(http::Client& http, core::RateLimiter& limiter);
    boost::asio::awaitable<MediaDownload> download(std::string google_url, std::size_t max_bytes) override;

private:
    http::Client& http_;
    core::RateLimiter& limiter_;
};

}  // namespace poni::google
