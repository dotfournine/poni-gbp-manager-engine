#include "http/client.hpp"

#include "core/text.hpp"
#include "core/version.hpp"
#include "domain/push.hpp"
#include "http/h2.hpp"

#include <boost/asio/buffer.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/redirect_error.hpp>
#include <boost/asio/write.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/this_coro.hpp>
#include <boost/asio/use_awaitable.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/error.hpp>
#include <boost/beast/http/file_body.hpp>
#include <boost/beast/http/parser.hpp>
#include <boost/beast/http/read.hpp>
#include <boost/beast/http/string_body.hpp>
#include <boost/beast/http/write.hpp>
#include <boost/beast/ssl/ssl_stream.hpp>
#include <boost/system/errc.hpp>
#include <boost/url/encode.hpp>
#include <boost/url/grammar/hexdig_chars.hpp>
#include <boost/url/rfc/unreserved_chars.hpp>

#include <openssl/err.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <format>
#include <stdexcept>

namespace poni::http {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace bhttp = beast::http;
namespace ssl = asio::ssl;
using tcp = asio::ip::tcp;
using namespace std::chrono_literals;

namespace {

// The URL's host as the host checks compare it: lower case, without trailing dots.
std::string normal_host(const boost::urls::url& url) {
    std::string host = text::ascii_lower(url.host());
    while (host.ends_with('.')) host.pop_back();
    return host;
}

// Whether the URL's host is `domain` or a name under it, whatever its case and trailing dots.
bool host_under(const boost::urls::url& url, std::string_view domain) {
    const std::string host = normal_host(url);
    return host == domain || (host.ends_with(domain) && host[host.size() - domain.size() - 1] == '.');
}

bhttp::request<bhttp::string_body> build(ClientRequest& request, const std::string& host) {
    const auto verb = request.method == ClientMethod::post    ? bhttp::verb::post
                      : request.method == ClientMethod::put   ? bhttp::verb::put
                      : request.method == ClientMethod::del   ? bhttp::verb::delete_
                      : request.method == ClientMethod::patch ? bhttp::verb::patch
                                                              : bhttp::verb::get;
    std::string target(request.url.encoded_target());
    if (target.empty()) target = "/";
    bhttp::request<bhttp::string_body> out{verb, target, 11};
    // A non-default port belongs in Host (RFC 9110).
    out.set(bhttp::field::host, request.url.has_port() ? std::format("{}:{}", host, std::string_view(request.url.port())) : host);
    out.set(bhttp::field::user_agent, std::format("poni-gbp-engine/{}", core::kVersion));
    out.set(bhttp::field::accept, "application/json");
    for (const auto& [name, value] : request.headers) out.set(name, value);
    if (request.file) {
        // The message carries the header alone; exchange() writes the file after it.
        if (!request.content_type.empty()) out.set(bhttp::field::content_type, request.content_type);
        out.content_length(request.file->size());
    } else if (!request.body.empty() || verb != bhttp::verb::get) {
        if (!request.content_type.empty()) out.set(bhttp::field::content_type, request.content_type);
        out.body() = std::move(request.body);
        out.prepare_payload();
    }
    return out;
}

// `message` is built from `request`, whose file, timeout and answer options
// are read here (build() took only its body).
template <class Stream>
asio::awaitable<ClientResponse> exchange(Stream& stream, beast::tcp_stream& tcp_layer, bhttp::request<bhttp::string_body>& message,
                                         const ClientRequest& request) {
    const auto timeout = request.timeout;
    tcp_layer.expires_after(timeout);
    if (const auto* file = request.file.get()) {
        bhttp::request_serializer<bhttp::string_body> serializer{message};
        co_await bhttp::async_write_header(stream, serializer, asio::use_awaitable);
        tcp_layer.expires_after(timeout);
        co_await asio::async_write(stream, asio::buffer(file->bytes().data(), file->size()), asio::use_awaitable);
    } else {
        co_await bhttp::async_write(stream, message, asio::use_awaitable);
    }

    beast::flat_buffer buffer;
    const auto limit = request.max_response_bytes.value_or(kMaxResponseBytes);
    if (request.response_to_file) {
        // To disk, not to memory (D-101): a file that has no name, so it is gone with the
        // answer whatever happens, mapped once the answer is complete. The parser closes
        // its descriptor when it goes; the mapping keeps the file.
        bhttp::response_parser<bhttp::file_body> parser;
        parser.body_limit(limit);
        parser.get().body().file().native_handle(core::nameless_file());
        tcp_layer.expires_after(timeout);
        co_await bhttp::async_read(stream, buffer, parser, asio::use_awaitable);
        auto file = core::MappedFile::map(parser.get().body().file().native_handle());
        co_return ClientResponse{.status = parser.get().result_int(), .body = {}, .file = std::move(file)};
    }
    bhttp::response_parser<bhttp::string_body> parser;
    parser.body_limit(limit);
    tcp_layer.expires_after(timeout);
    co_await bhttp::async_read(stream, buffer, parser, asio::use_awaitable);
    auto response = parser.release();
    co_return ClientResponse{.status = response.result_int(), .body = std::move(response.body())};
}

// What the mock stands in for (D-087). Pub/Sub, Cloud Storage and the
// metadata server are not here: against the mock they are refused.
// A mock without the list of users answers 404, which the engine takes as a
// list it could not read and changes nothing; `poni-tools mock-google` has it.
constexpr std::array<std::string_view, 9> kMockedHosts{
    "accounts.google.com",                          // the consent page of connecting an account (a browser address)
    "oauth2.googleapis.com",                        // tokens
    "mybusinessaccountmanagement.googleapis.com",   // accounts
    "mybusinessbusinessinformation.googleapis.com", // locations
    "mybusiness.googleapis.com",                    // reviews and the reply
    "businessprofileperformance.googleapis.com",    // the Performance API
    "gmail.googleapis.com",                         // sending email
    "admin.googleapis.com",                         // the Workspace directory: the list of users
    "places.googleapis.com",                        // Google Places: a place's time zone (D-109)
};

}  // namespace

std::optional<boost::urls::url> google_mock_address(const boost::urls::url& mock, const boost::urls::url& google) {
    if (google.scheme_id() != boost::urls::scheme::https || google.has_port() || google.has_userinfo()) return std::nullopt;
    const std::string host = google.host();
    if (!std::ranges::contains(kMockedHosts, std::string_view(host))) return std::nullopt;
    boost::urls::url out = mock;
    out.set_encoded_path("");
    out.segments().push_back(host);
    // The path as it is: its segments are already percent-encoded, so an id still can't change it.
    for (const auto segment : google.encoded_segments()) out.encoded_segments().push_back(segment);
    if (google.has_query()) out.set_encoded_query(google.encoded_query());
    return out;
}

bool is_google_address(const boost::urls::url& url) {
    for (const std::string_view domain : {"googleapis.com", "google.com", "google.internal", "googleusercontent.com"}) {
        if (host_under(url, domain)) return true;
    }
    return false;
}

std::string form_encode(std::string_view value) { return boost::urls::encode(value, boost::urls::unreserved_chars); }

namespace {

constexpr std::string_view kGbpHost = "mybusiness.googleapis.com";
constexpr std::string_view kDirectoryHost = "admin.googleapis.com";
constexpr std::string_view kPlacesHost = "places.googleapis.com";
constexpr std::string_view kPlacesRefusal = "the outbound client only sends Google Places a GET of one place's time zone";
constexpr std::string_view kMediaDomain = "googleusercontent.com";
constexpr std::string_view kMediaRefusal =
    "at Google's media hosts the engine takes one GET: a post's photo, https://lh<n>.googleusercontent.com/p/<id>=s0 (D-114)";
constexpr std::array<std::string_view, 2> kApnsHosts{"api.push.apple.com", "api.sandbox.push.apple.com"};

// ASCII, whatever the locale.
bool is_letter_or_digit(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

}  // namespace

// So no id is empty, a dot segment (a server that resolves those would take
// ".../localPosts/.." for the location itself), or holds a separator,
// encoded or not.
bool is_plain_id(std::string_view id) {
    return !id.empty() && id.size() <= 128 &&
           std::ranges::all_of(id, [](unsigned char c) { return is_letter_or_digit(c) || c == '-' || c == '_'; });
}

// Google documents no maximum length for a place id; the cap only keeps an address bounded.
bool is_place_id(std::string_view id) {
    return !id.empty() && id.size() <= 1024 &&
           std::ranges::all_of(id, [](unsigned char c) { return is_letter_or_digit(c) || c == '-' || c == '_'; });
}

namespace {

// A group's address as PONI_DIRECTORY_ADMIN_GROUP names it: 3 to 254 letters, digits, '.', '-', '_' and '+', and one
// '@', neither first nor last. Nothing that is a separator in a path or a query, and nothing percent-encoded.
bool is_group_key(std::string_view key) {
    const auto at = key.find('@');
    return key.size() >= 3 && key.size() <= 254 && at != 0 && at != std::string_view::npos && at != key.size() - 1 &&
           key.find('@', at + 1) == std::string_view::npos && std::ranges::all_of(key, [](unsigned char c) {
               return is_letter_or_digit(c) || c == '.' || c == '-' || c == '_' || c == '+' || c == '@';
           });
}

// Whether `url` is https://<host>/<shape> and nothing else. An empty entry
// of `shape` stands for an id. The address must equal the one built here
// from the same parts, character for character: then
// there is no port, user or fragment, nothing is percent-encoded, and what
// was checked is what is sent. `query`: the query the address must end in,
// as the caller built it from parts it has checked; without one the address
// has no query at all. `is_id`: what an id segment may be.
template <std::size_t N>
bool has_shape(const boost::urls::url& url, std::string_view host, const std::array<std::string_view, N>& shape, std::string_view query = {},
               bool (*is_id)(std::string_view) = is_plain_id) {
    if (url.scheme_id() != boost::urls::scheme::https || url.host() != host) return false;
    const auto segments = url.segments();
    if (segments.size() != shape.size()) return false;
    boost::urls::url built("https://" + std::string(host));
    std::size_t i = 0;
    for (const auto& segment : segments) {
        const auto expected = shape[i++];
        if (expected.empty() ? !is_id(segment) : segment != expected) return false;
        built.segments().push_back(segment);
    }
    std::string written(built.buffer());
    if (!query.empty()) written.append("?").append(query);
    return written == url.buffer();
}

// "updateMask=a,b" built again from the names in `query`, if that is all it
// is: one parameter, one or more of the six names, each once. Nothing otherwise.
std::optional<std::string> checked_update_mask(std::string_view query) {
    constexpr std::string_view key = "updateMask=";
    if (!query.starts_with(key)) return std::nullopt;
    std::string built(key);
    std::array<bool, kLocalPostUpdateFields.size()> seen{};
    std::string_view rest = query.substr(key.size());
    for (bool first = true;; first = false) {
        const auto comma = rest.find(',');
        const auto name = rest.substr(0, comma);
        const auto known = std::ranges::find(kLocalPostUpdateFields, name);
        if (known == kLocalPostUpdateFields.end()) return std::nullopt;  // also an empty name: no mask, or a stray comma
        auto& taken = seen[static_cast<std::size_t>(known - kLocalPostUpdateFields.begin())];
        if (taken) return std::nullopt;
        taken = true;
        if (!first) built.push_back(',');
        built.append(*known);
        if (comma == std::string_view::npos) break;
        rest.remove_prefix(comma + 1);
    }
    return built;
}

// `query` if it is one of the Admin SDK's lists as the engine asks for it,
// `list` (its parameters, in their order), alone or followed by
// "&pageToken=" and a token of 1 to 2,048 unreserved characters and %XX
// escapes, the characters form_encode leaves and writes. So a token cannot
// add a parameter, a path or a fragment. Nothing otherwise.
std::optional<std::string_view> checked_list_query(std::string_view query, std::string_view list) {
    constexpr std::string_view page = "&pageToken=";
    constexpr std::size_t kMaxTokenLength = 2048;
    if (!query.starts_with(list)) return std::nullopt;
    const std::string_view rest = query.substr(list.size());
    if (rest.empty()) return query;
    if (!rest.starts_with(page)) return std::nullopt;
    const std::string_view token = rest.substr(page.size());
    if (token.empty() || token.size() > kMaxTokenLength) return std::nullopt;
    constexpr auto hex = boost::urls::grammar::hexdig_chars;
    for (std::size_t i = 0; i < token.size(); ++i) {
        if (boost::urls::unreserved_chars(token[i])) continue;
        const bool escape = token[i] == '%' && i + 2 < token.size() && hex(token[i + 1]) && hex(token[i + 2]);
        if (!escape) return std::nullopt;
        i += 2;
    }
    return query;
}

// A host name of letters, digits, '.' and '-', or an IP address. Anything
// else (an encoded NUL, a space, another alphabet) can be one name to this
// client's rules and another to the resolver and the certificate check.
bool is_plain_host(const boost::urls::url& url) {
    if (url.host_type() == boost::urls::host_type::ipv4 || url.host_type() == boost::urls::host_type::ipv6) return true;
    if (url.host_type() != boost::urls::host_type::name) return false;
    const std::string_view written = url.encoded_host();
    return !written.empty() &&
           std::ranges::all_of(written, [](unsigned char c) { return is_letter_or_digit(c) || c == '.' || c == '-'; });
}

bool breaks_a_line(std::string_view text) { return text.find_first_of(std::string_view("\r\n\0", 3)) != std::string_view::npos; }

constexpr std::string_view kStorageHost = "storage.googleapis.com";

bool is_lower_or_digit(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'); }

// A bucket's name as Cloud Storage has them: 3 to 222 of a-z, 0-9, '-', '_'
// and '.', beginning and ending with a letter or a digit. So never empty,
// "." or "..": a dot segment survives being built again and compared, and a
// server that resolves one would take ".../b/../o" for another address.
bool is_bucket_name(std::string_view name) {
    return name.size() >= 3 && name.size() <= 222 && is_lower_or_digit(name.front()) && is_lower_or_digit(name.back()) &&
           std::ranges::all_of(name, [](unsigned char c) { return is_lower_or_digit(c) || c == '-' || c == '_' || c == '.'; });
}

// A report's page ("r/") or archive ("a/"): the prefix, a token of 43
// characters (A-Z a-z 0-9 - _), '.', and an extension of 1 to 8 of a-z 0-9.
// storage::is_report_page and storage::is_report_archive, written again
// (client.hpp says why). Returns the extension, or nothing.
std::optional<std::string_view> report_object_extension(std::string_view name, std::string_view prefix) {
    constexpr std::size_t kTokenLength = 43;
    if (!name.starts_with(prefix)) return std::nullopt;
    name.remove_prefix(prefix.size());
    if (name.size() < kTokenLength + 2 || name.size() > kTokenLength + 9 || name[kTokenLength] != '.') return std::nullopt;
    const auto token = name.substr(0, kTokenLength);
    const auto extension = name.substr(kTokenLength + 1);
    if (!std::ranges::all_of(token, [](unsigned char c) { return is_letter_or_digit(c) || c == '-' || c == '_'; })) return std::nullopt;
    if (!std::ranges::all_of(extension, is_lower_or_digit)) return std::nullopt;
    return extension;
}

// The decoded segments of `url` if it is https on Cloud Storage's host as
// the engine writes it and has `count` of them; nothing otherwise.
std::optional<std::vector<std::string>> storage_segments(const boost::urls::url& url, std::size_t count) {
    if (url.scheme_id() != boost::urls::scheme::https || url.host() != kStorageHost) return std::nullopt;
    const auto segments = url.segments();
    if (segments.size() != count) return std::nullopt;
    return std::vector<std::string>(segments.begin(), segments.end());
}

// Whether `written` (an address, or the part of it before its query) is the
// address built from `segments`, character for character: no port, user or
// fragment, and nothing percent-encoded but what building it encodes, which
// for the names the shapes take is the '/' of an object's name, as %2F.
bool is_storage_address_of(std::string_view written, const std::vector<std::string>& segments) {
    boost::urls::url built("https://storage.googleapis.com");
    for (const auto& segment : segments) built.segments().push_back(segment);
    return std::string_view(built.buffer()) == written;
}

}  // namespace

bool is_reply_url(const boost::urls::url& url) {
    static constexpr std::array<std::string_view, 8> shape{"v4", "accounts", "", "locations", "", "reviews", "", "reply"};
    return has_shape(url, kGbpHost, shape);
}

bool is_local_post_collection_url(const boost::urls::url& url) {
    static constexpr std::array<std::string_view, 6> shape{"v4", "accounts", "", "locations", "", "localPosts"};
    return has_shape(url, kGbpHost, shape);
}

bool is_local_post_url(const boost::urls::url& url) {
    static constexpr std::array<std::string_view, 7> shape{"v4", "accounts", "", "locations", "", "localPosts", ""};
    return has_shape(url, kGbpHost, shape);
}

bool is_local_post_update_url(const boost::urls::url& url) {
    static constexpr std::array<std::string_view, 7> shape{"v4", "accounts", "", "locations", "", "localPosts", ""};
    if (!url.has_query()) return false;
    // The query as it is written, not decoded: an encoded comma or name is not one of the six.
    const auto query = url.encoded_query();
    const auto mask = checked_update_mask(std::string_view(query.data(), query.size()));
    return mask && has_shape(url, kGbpHost, shape, *mask);
}

bool is_batch_get_reviews_url(const boost::urls::url& url) {
    static constexpr std::array<std::string_view, 4> shape{"v4", "accounts", "", "locations:batchGetReviews"};
    return has_shape(url, kGbpHost, shape);
}

bool is_directory_user_list_url(const boost::urls::url& url) {
    static constexpr std::array<std::string_view, 4> shape{"admin", "directory", "v1", "users"};
    if (!url.has_query()) return false;
    // The query as it is written, not decoded: an encoded '&' or '=' is part of the token, not a parameter.
    const auto written = url.encoded_query();
    const auto query = checked_list_query(std::string_view(written.data(), written.size()), "customer=my_customer&maxResults=500");
    return query && has_shape(url, kDirectoryHost, shape, *query);
}

bool is_directory_group_members_url(const boost::urls::url& url) {
    static constexpr std::array<std::string_view, 6> shape{"admin", "directory", "v1", "groups", "", "members"};
    if (!url.has_query()) return false;
    const auto written = url.encoded_query();
    const auto query = checked_list_query(std::string_view(written.data(), written.size()), "includeDerivedMembership=true&maxResults=200");
    return query && has_shape(url, kDirectoryHost, shape, *query, is_group_key);
}

bool is_directory_host(const boost::urls::url& url) {
    return normal_host(url) == kDirectoryHost;
}

bool is_places_host(const boost::urls::url& url) {
    return normal_host(url) == kPlacesHost;
}

bool is_media_download_url(const boost::urls::url& url) {
    constexpr std::string_view suffix = ".googleusercontent.com";
    constexpr std::string_view full_size = "=s0";
    if (url.scheme_id() != boost::urls::scheme::https || url.host_type() != boost::urls::host_type::name) return false;
    // lh<1 to 3 digits>.googleusercontent.com, as Google writes it: lower case, no trailing dot.
    const std::string host = url.host();
    if (!host.starts_with("lh") || !host.ends_with(suffix) || host.size() <= 2 + suffix.size()) return false;
    const std::string_view digits = std::string_view(host).substr(2, host.size() - 2 - suffix.size());
    if (digits.size() > 3 || !std::ranges::all_of(digits, [](unsigned char c) { return c >= '0' && c <= '9'; })) return false;
    const auto segments = url.segments();
    if (segments.size() != 2 || segments.front() != "p") return false;
    // has_shape cannot say "an id and then =s0": the same check, written out for this one segment.
    const std::string photo = segments.back();
    if (!photo.ends_with(full_size) || !is_plain_id(std::string_view(photo).substr(0, photo.size() - full_size.size()))) return false;
    boost::urls::url built("https://" + host);
    built.segments() = {"p", photo};
    return built.buffer() == url.buffer();
}

bool is_body_limit(const boost::system::error_code& code) { return code == bhttp::error::body_limit; }

namespace {

// https://places.googleapis.com/v1/places/{id}: no query, so neither a key
// nor a field mask travels in the address (both are headers).
bool is_place_url(const boost::urls::url& url) {
    static constexpr std::array<std::string_view, 3> shape{"v1", "places", ""};
    return has_shape(url, kPlacesHost, shape, {}, is_place_id);
}

}  // namespace

bool is_place_time_zone_request(const ClientRequest& request) {
    if (request.method != ClientMethod::get || !is_place_url(request.url)) return false;
    // One mask and only the time zone: another field is another (dearer) SKU, and "*" is every field.
    int masks = 0;
    for (const auto& [name, value] : request.headers) {
        if (text::ascii_iequals(name, "X-Goog-FieldMask") && (++masks > 1 || value != "timeZone")) return false;
    }
    return masks == 1;
}

bool is_gbp_host(const boost::urls::url& url) {
    return normal_host(url) == kGbpHost;
}

bool is_apns_host(const boost::urls::url& url) {
    return std::ranges::contains(kApnsHosts, std::string_view(normal_host(url)));
}

bool is_apns_device_url(const boost::urls::url& url) {
    if (url.scheme_id() != boost::urls::scheme::https || !std::ranges::contains(kApnsHosts, std::string_view(url.host()))) return false;
    const auto segments = url.segments();
    if (segments.size() != 3) return false;
    auto it = segments.begin();
    if (*it++ != "3" || *it++ != "device") return false;
    const std::string token = *it;
    if (!domain::is_device_token(token)) return false;
    // Built again from its parts, so no port, user, query, fragment or encoding slips through.
    boost::urls::url built;
    built.set_scheme_id(boost::urls::scheme::https);
    built.set_host_name(url.host());
    built.segments() = {"3", "device", token};
    return built.buffer() == url.buffer();
}

bool is_storage_host(const boost::urls::url& url) {
    return normal_host(url) == kStorageHost;
}

bool is_storage_upload_url(const boost::urls::url& url) {
    const auto s = storage_segments(url, 6);
    if (!s || (*s)[0] != "upload" || (*s)[1] != "storage" || (*s)[2] != "v1" || (*s)[3] != "b" || !is_bucket_name((*s)[4]) || (*s)[5] != "o") {
        return false;
    }
    // Up to the query, which is not looked at: it names the kind of upload, and for a file the object.
    const std::string_view written = url.buffer();
    return is_storage_address_of(written.substr(0, written.find('?')), *s);
}

bool is_report_page_copy_url(const boost::urls::url& url, std::string_view public_bucket) {
    if (!is_bucket_name(public_bucket)) return false;
    const auto s = storage_segments(url, 11);
    if (!s || (*s)[0] != "storage" || (*s)[1] != "v1" || (*s)[2] != "b" || (*s)[3] != public_bucket || (*s)[4] != "o" || (*s)[6] != "rewriteTo" ||
        (*s)[7] != "b" || (*s)[8] != public_bucket || (*s)[9] != "o") {
        return false;
    }
    const auto page = report_object_extension((*s)[5], "r/");
    const auto archive = report_object_extension((*s)[10], "a/");
    return page && archive && *page == *archive && is_storage_address_of(url.buffer(), *s);
}

bool is_report_page_delete_url(const boost::urls::url& url, std::string_view public_bucket) {
    if (!is_bucket_name(public_bucket)) return false;
    const auto s = storage_segments(url, 6);
    if (!s || (*s)[0] != "storage" || (*s)[1] != "v1" || (*s)[2] != "b" || (*s)[3] != public_bucket || (*s)[4] != "o") return false;
    return report_object_extension((*s)[5], "r/") && is_storage_address_of(url.buffer(), *s);
}

namespace {

// Cloud Storage, however its host is written: a read, an upload, and in the public bucket the copy of a report's page
// to the archive and the delete of the original (D-104), each address only as the engine writes it.
std::optional<std::string_view> why_storage_refused(ClientMethod method, const boost::urls::url& url, std::string_view public_bucket) {
    switch (method) {
        case ClientMethod::get: return std::nullopt;
        case ClientMethod::post:
            if (!is_storage_upload_url(url) && !is_report_page_copy_url(url, public_bucket)) {
                return "the outbound client only sends Cloud Storage an upload, or the copy of a report's page to the archive in the public bucket";
            }
            return std::nullopt;
        case ClientMethod::del:
            if (!is_report_page_delete_url(url, public_bucket)) {
                return "the outbound client only sends Cloud Storage a DELETE of a report's page in the public bucket";
            }
            return std::nullopt;
        case ClientMethod::put:
        case ClientMethod::patch: return "the outbound client sends Cloud Storage no PUT and no PATCH";
    }
    return "the outbound client does not know this method";
}

}  // namespace

namespace {

// googleusercontent.com or any host under it, however it is written (case, trailing dots): Google's media hosts.
bool is_media_host(const boost::urls::url& url) { return host_under(url, kMediaDomain); }

// The Google hosts the client only reads from, each one request wide.
std::optional<std::string_view> why_read_only_host_refused(ClientMethod method, const boost::urls::url& url) {
    if (is_directory_host(url) && (method != ClientMethod::get || (!is_directory_user_list_url(url) && !is_directory_group_members_url(url)))) {
        return "the outbound client only sends Google's Admin SDK a GET of the list of users or of the admin group's members";
    }
    // The field mask is a header: the whole request is checked in the overload that takes it.
    if (is_places_host(url) && (method != ClientMethod::get || !is_place_url(url))) return kPlacesRefusal;
    // A post's photo for a copy (D-114), and nothing else on any media host.
    if (is_media_host(url) && (method != ClientMethod::get || !is_media_download_url(url))) return kMediaRefusal;
    return std::nullopt;
}

}  // namespace

std::optional<std::string_view> why_refused(ClientMethod method, const boost::urls::url& url, std::string_view public_bucket) {
    if (!is_plain_host(url)) return "the outbound client only sends to a host named with letters, digits, '.' and '-'";
    // The host however it is written; the one allowed address only as the engine writes it.
    if (is_apns_host(url) && (method != ClientMethod::post || !is_apns_device_url(url))) {
        return "the outbound client only sends Apple's push service a POST of a notification to one device";
    }
    if (is_storage_host(url)) return why_storage_refused(method, url, public_bucket);
    if (const auto refusal = why_read_only_host_refused(method, url)) return refusal;
    switch (method) {
        case ClientMethod::get: return std::nullopt;
        case ClientMethod::put:
            if (!is_reply_url(url)) return "the outbound client only sends PUT for a reply to a review";
            return std::nullopt;
        case ClientMethod::del:
            if (!is_local_post_url(url)) return "the outbound client only sends DELETE for a local post";
            return std::nullopt;
        case ClientMethod::patch:
            if (!is_local_post_update_url(url)) {
                return "the outbound client only sends PATCH for a local post, with the fields the edit changes";
            }
            return std::nullopt;
        case ClientMethod::post:
            // The host however it is written; the two allowed addresses only as Google writes them.
            if (is_gbp_host(url) && !is_local_post_collection_url(url) && !is_batch_get_reviews_url(url)) {
                return "the outbound client only sends a POST to Google Business Profile to create a local post or to read reviews";
            }
            return std::nullopt;
    }
    return "the outbound client does not know this method";
}

std::optional<std::string_view> why_refused(const ClientRequest& request, std::string_view public_bucket) {
    if (const auto refusal = why_refused(request.method, request.url, public_bucket)) return refusal;
    if (is_places_host(request.url) && !is_place_time_zone_request(request)) return kPlacesRefusal;
    // Google's front ends take a method from these headers on a POST; the
    // others would change where the request goes or how its body is read.
    static constexpr std::array<std::string_view, 6> forbidden{"Host",           "X-HTTP-Method-Override", "X-HTTP-Method",
                                                               "X-Method-Override", "Content-Length",         "Transfer-Encoding"};
    for (const auto& [name, value] : request.headers) {
        if (std::ranges::any_of(forbidden, [&](std::string_view f) { return text::ascii_iequals(name, f); })) {
            return "the outbound client sets the method, the host and the length of a request itself";
        }
        if (breaks_a_line(name) || breaks_a_line(value)) return "the outbound client sends no header that holds a line break";
    }
    if (breaks_a_line(request.content_type)) return "the outbound client sends no header that holds a line break";
    if (request.method == ClientMethod::del && (!request.body.empty() || request.file)) return "the outbound client sends a DELETE without a body";
    if (request.file && request.method != ClientMethod::post) return "the outbound client sends a file only in a POST";
    if (request.response_to_file && request.method != ClientMethod::get) return "the outbound client takes a response into a file only for a GET";
    return std::nullopt;
}

namespace {

using TlsStream = beast::ssl_stream<beast::tcp_stream>;

[[noreturn]] void tls_error(const char* what) {
    throw boost::system::system_error(boost::system::error_code(static_cast<int>(::ERR_get_error()), asio::error::get_ssl_category()),
                                      what);
}

// A TLS connection to `host`, its certificate checked against that name.
// `alpn`: the protocols to offer, in ALPN's wire form; empty offers none.
asio::awaitable<TlsStream> connect_tls(ssl::context& tls, const std::string& host, const std::string& port, std::chrono::seconds timeout,
                                       std::string_view alpn = {}) {
    const auto ex = co_await asio::this_coro::executor;
    tcp::resolver resolver(ex);
    const auto endpoints = co_await resolver.async_resolve(host, port, asio::use_awaitable);
    TlsStream stream(ex, tls);
    if (!SSL_set_tlsext_host_name(stream.native_handle(), host.c_str())) tls_error("SNI");
    if (!alpn.empty() && SSL_set_alpn_protos(stream.native_handle(), reinterpret_cast<const unsigned char*>(alpn.data()),
                                             static_cast<unsigned>(alpn.size())) != 0) {
        tls_error("ALPN");
    }
    stream.set_verify_callback(ssl::host_name_verification(host));
    auto& tcp_layer = beast::get_lowest_layer(stream);
    tcp_layer.expires_after(timeout);
    co_await tcp_layer.async_connect(endpoints, asio::use_awaitable);
    tcp_layer.expires_after(timeout);
    co_await stream.async_handshake(ssl::stream_base::client, asio::use_awaitable);
    co_return stream;
}

// Best-effort close_notify; servers often just drop the connection.
asio::awaitable<void> close_tls(TlsStream& stream) {
    boost::system::error_code ignored;
    beast::get_lowest_layer(stream).expires_after(3s);
    co_await stream.async_shutdown(asio::redirect_error(asio::use_awaitable, ignored));
}

}  // namespace

asio::awaitable<ClientResponse> NetClient::send(ClientRequest request) {
    const auto ex = co_await asio::this_coro::executor;
    if (request.url.scheme_id() != boost::urls::scheme::https && request.url.scheme_id() != boost::urls::scheme::http) {
        throw std::invalid_argument("outbound requests need an http or https URL");
    }
    // What may change something at Google is four address shapes wide, and two in the public bucket (client.hpp).
    if (const auto refusal = why_refused(request, public_bucket_)) throw std::invalid_argument(std::string(*refusal));
    if (google_mock_ && is_google_address(request.url)) {
        auto mocked = google_mock_address(*google_mock_, request.url);
        // A mock database must never reach a real Google service, nor a real one the mock (D-087).
        if (!mocked) throw std::invalid_argument("against the Google mock the engine calls no other Google service");
        request.url = std::move(*mocked);
    }
    const bool https = request.url.scheme_id() == boost::urls::scheme::https;
    const std::string host = request.url.host();
    const std::string port = request.url.has_port() ? std::string(request.url.port()) : (https ? "443" : "80");
    const auto timeout = request.timeout;
    auto message = build(request, host);

    if (!https) {
        tcp::resolver resolver(ex);
        const auto endpoints = co_await resolver.async_resolve(host, port, asio::use_awaitable);
        beast::tcp_stream stream(ex);
        stream.expires_after(timeout);
        co_await stream.async_connect(endpoints, asio::use_awaitable);
        auto response = co_await exchange(stream, stream, message, request);
        boost::system::error_code ignored;
        stream.socket().shutdown(tcp::socket::shutdown_both, ignored);
        co_return response;
    }

    auto stream = co_await connect_tls(tls_, host, port, timeout);
    auto response = co_await exchange(stream, beast::get_lowest_layer(stream), message, request);
    co_await close_tls(stream);
    co_return response;
}

asio::awaitable<std::vector<ClientResponse>> NetClient::send_h2(std::vector<ClientRequest> requests) {
    if (requests.empty()) co_return std::vector<ClientResponse>{};
    for (const auto& request : requests) {
        if (const auto refusal = why_refused(request, public_bucket_)) throw std::invalid_argument(std::string(*refusal));
        // Apple's push service is the one server the engine speaks HTTP/2 to (D-097).
        if (!is_apns_device_url(request.url)) throw std::invalid_argument("the outbound client speaks HTTP/2 only to Apple's push service");
        if (request.file) throw std::invalid_argument("the outbound client sends no file over HTTP/2");
        if (request.response_to_file) throw std::invalid_argument("the outbound client reads no response into a file over HTTP/2");
        if (request.url.host() != requests.front().url.host()) throw std::invalid_argument("the requests of one HTTP/2 connection go to one host");
    }
    const std::string host = requests.front().url.host();
    const auto timeout = requests.front().timeout;
    std::vector<H2Request> framed;
    for (auto& request : requests) {
        H2Request out{.authority = host, .path = std::string(request.url.encoded_path()), .headers = {}, .body = std::move(request.body)};
        // HTTP/2 names are lower case; the request's own headers after the client's.
        out.headers.emplace_back("user-agent", std::format("poni-gbp-engine/{}", core::kVersion));
        out.headers.emplace_back("accept", "application/json");
        for (auto& [name, value] : request.headers) out.headers.emplace_back(text::ascii_lower(name), std::move(value));
        if (!request.content_type.empty()) out.headers.emplace_back("content-type", request.content_type);
        framed.push_back(std::move(out));
    }
    H2Exchange exchange(std::move(framed), 64 * 1024);

    // HTTP/2 is agreed in the handshake (ALPN), for this connection only.
    static constexpr std::string_view kH2{"\x02h2", 3};
    auto stream = co_await connect_tls(tls_, host, "443", timeout, kH2);
    const unsigned char* agreed = nullptr;
    unsigned agreed_length = 0;
    SSL_get0_alpn_selected(stream.native_handle(), &agreed, &agreed_length);
    if (std::string_view(reinterpret_cast<const char*>(agreed), agreed_length) != "h2") {
        throw boost::system::system_error(boost::system::errc::make_error_code(boost::system::errc::protocol_not_supported),
                                          "the server does not speak HTTP/2");
    }

    auto& tcp_layer = beast::get_lowest_layer(stream);
    std::array<char, 16 * 1024> buffer{};
    for (;;) {
        if (const auto out = exchange.take_output(); !out.empty()) {
            tcp_layer.expires_after(timeout);
            co_await asio::async_write(stream, asio::buffer(out), asio::use_awaitable);
        }
        if (exchange.done()) break;
        tcp_layer.expires_after(timeout);
        const auto n = co_await stream.async_read_some(asio::buffer(buffer), asio::use_awaitable);
        exchange.feed(std::string_view(buffer.data(), n));
    }
    auto answers = exchange.take_responses();

    // Goodbye, best effort: every answer is in.
    exchange.finish();
    const auto goodbye = exchange.take_output();
    boost::system::error_code ignored;
    tcp_layer.expires_after(3s);
    co_await asio::async_write(stream, asio::buffer(goodbye), asio::redirect_error(asio::use_awaitable, ignored));
    co_await close_tls(stream);

    std::vector<ClientResponse> out;
    out.reserve(answers.size());
    for (auto& answer : answers) out.push_back(ClientResponse{.status = answer.status, .body = std::move(answer.body)});
    co_return out;
}

}  // namespace poni::http
