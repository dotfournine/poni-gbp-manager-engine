#include "connectors/google/media.hpp"

#include <boost/system/system_error.hpp>
#include <boost/url/parse.hpp>

#include <algorithm>
#include <chrono>
#include <exception>
#include <format>
#include <optional>
#include <stdexcept>
#include <utility>

namespace poni::google {

namespace asio = boost::asio;

namespace {

constexpr std::string_view kPhotoHostSuffix = ".googleusercontent.com";
// The full size of a photo: without it the media host serves a small preview.
constexpr std::string_view kFullSize = "=s0";
// Each stage (connect, TLS handshake, write, read): a copy waits for its photos, and answers within about two minutes.
constexpr std::chrono::seconds kStageTimeout{15};

// lh<1 to 3 digits>.googleusercontent.com, exactly as Google writes it. The
// outbound client holds the same rule (http::is_media_download_url), on purpose
// a second time: what a connector builds may not widen what goes out.
bool is_photo_host(std::string_view host) {
    if (!host.starts_with("lh") || !host.ends_with(kPhotoHostSuffix) || host.size() <= 2 + kPhotoHostSuffix.size()) return false;
    const auto digits = host.substr(2, host.size() - 2 - kPhotoHostSuffix.size());
    return digits.size() <= 3 && std::ranges::all_of(digits, [](char c) { return c >= '0' && c <= '9'; });
}

}  // namespace

std::optional<boost::urls::url> media_download_url(std::string_view google_url) {
    const auto parsed = boost::urls::parse_uri(google_url);
    if (!parsed) return std::nullopt;
    const boost::urls::url_view& written = *parsed;
    if (written.scheme_id() != boost::urls::scheme::https || written.has_userinfo() || written.has_port() || written.has_query() ||
        written.has_fragment() || written.host_type() != boost::urls::host_type::name) {
        return std::nullopt;
    }
    const std::string host = written.host();
    if (!is_photo_host(host)) return std::nullopt;
    const auto segments = written.segments();
    if (segments.size() != 2 || segments.front() != "p") return std::nullopt;
    const std::string id = segments.back();
    if (!http::is_plain_id(id)) return std::nullopt;
    // As Google writes it, character for character: nothing encoded, nothing after the id.
    boost::urls::url built("https://" + host);
    built.segments() = {"p", id};
    if (std::string_view(built.buffer()) != google_url) return std::nullopt;
    built.segments() = {"p", id + std::string(kFullSize)};
    return built;
}

HttpMediaDownloader::HttpMediaDownloader(http::Client& http, core::RateLimiter& limiter) : http_(http), limiter_(limiter) {}

asio::awaitable<MediaDownload> HttpMediaDownloader::download(std::string google_url, std::size_t max_bytes) {
    using Outcome = MediaDownload::Outcome;
    auto address = media_download_url(google_url);
    if (!address) co_return MediaDownload{.outcome = Outcome::not_allowed, .file = {}, .detail = "not the address of a post's photo at Google"};

    // No token and no key: the media host serves a post's photo to whoever has its address.
    http::ClientRequest request{.method = http::ClientMethod::get,
                                .url = std::move(*address),
                                // Google's image servers pick the format by it; these are the two a post's photo may be.
                                .headers = {{"Accept", "image/jpeg, image/png"}},
                                .timeout = kStageTimeout,
                                .max_response_bytes = max_bytes,
                                .response_to_file = true};

    co_await limiter_.acquire(kMediaApi);
    std::optional<http::ClientResponse> response;
    MediaDownload failure;
    try {
        response = co_await http_.send(std::move(request));
    } catch (const boost::system::system_error& e) {
        // Reading stops at the cap, so a photo too large never lands on disk whole.
        failure = http::is_body_limit(e.code())
                      ? MediaDownload{.outcome = Outcome::too_large, .file = {}, .detail = std::format("larger than {} bytes", max_bytes)}
                      : MediaDownload{.outcome = Outcome::failed, .file = {}, .detail = "network error: " + e.code().message()};
    } catch (const std::invalid_argument& e) {
        // The client's rule refused it (always, against the Google mock): nothing went out.
        failure = MediaDownload{.outcome = Outcome::not_allowed, .file = {}, .detail = e.what()};
    } catch (const std::exception& e) {
        // The temporary folder is full or cannot be written: another try may pass.
        failure = MediaDownload{.outcome = Outcome::failed, .file = {}, .detail = std::string("local file: ") + e.what()};
    }
    if (!response) co_return failure;

    const auto status = response->status;
    if (response->ok()) {
        if (!response->file) co_return MediaDownload{.outcome = Outcome::failed, .file = {}, .detail = "the answer came without its file"};
        co_return MediaDownload{.outcome = Outcome::downloaded, .file = std::move(response->file), .detail = std::format("HTTP {}", status)};
    }
    // No redirect is followed: an address that moves is not the photo the read gave.
    const bool gone = status == 403 || status == 404 || status == 410 || (status >= 300 && status < 400);
    co_return MediaDownload{.outcome = gone ? Outcome::gone : Outcome::failed, .file = {}, .detail = std::format("HTTP {}", status)};
}

}  // namespace poni::google
