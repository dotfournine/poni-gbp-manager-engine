// The download of a post's photo from Google's media host (D-114) against a
// scripted HTTP client: the one request it sends, and what each answer, each
// failure and each address of another shape comes to. Nothing here reaches
// the network; every address is made up.

#include "connectors/google/media.hpp"
#include "unit/connector_fixture.hpp"

#include <gmock/gmock.h>

#include <cerrno>
#include <format>
#include <string>
#include <system_error>
#include <vector>

using namespace poni;
using Outcome = google::MediaDownload::Outcome;
using testing::HasSubstr;
using testing::Not;
using testing::StartsWith;

namespace {

constexpr std::string_view kPhoto = "https://lh3.googleusercontent.com/p/MADEUP1";
constexpr std::size_t kCap = 64;

class MediaDownload : public test::ConnectorTest {
protected:
    MediaDownload() : test::ConnectorTest({google::kMediaApi}) {}

    google::MediaDownload download(std::string_view address = kPhoto, std::size_t max_bytes = kCap) {
        return await(downloader_.download(std::string(address), max_bytes));
    }

    google::HttpMediaDownloader downloader_{http_, limiter_};
};

// A client whose every send fails to make its file, as with a full temporary folder.
struct NoRoomClient final : http::Client {
    boost::asio::awaitable<http::ClientResponse> send(http::ClientRequest) override {
        throw std::system_error(ENOSPC, std::generic_category(), "open of a file in the temporary folder");
        co_return http::ClientResponse{};
    }
    boost::asio::awaitable<std::vector<http::ClientResponse>> send_h2(std::vector<http::ClientRequest>) override {
        co_return std::vector<http::ClientResponse>{};
    }
};

}  // namespace

TEST_F(MediaDownload, TheAddressGetsTheFullSize) {
    const auto address = google::media_download_url(kPhoto);
    ASSERT_TRUE(address);
    EXPECT_EQ(address->buffer(), "https://lh3.googleusercontent.com/p/MADEUP1=s0");
    EXPECT_TRUE(http::is_media_download_url(*address));
    for (const auto* other : {"https://lh123.googleusercontent.com/p/a-B_9", "https://lh1.googleusercontent.com/p/x"}) {
        const auto built = google::media_download_url(other);
        ASSERT_TRUE(built) << other;
        EXPECT_TRUE(http::is_media_download_url(*built)) << other;
    }

    http_.reply(200, "photo bytes");
    ASSERT_EQ(download().outcome, Outcome::downloaded);
    ASSERT_EQ(http_.requests.size(), 1u);
    const auto& request = http_.requests[0];
    EXPECT_EQ(request.method, http::ClientMethod::get);
    EXPECT_EQ(request.url.buffer(), "https://lh3.googleusercontent.com/p/MADEUP1=s0");
    ASSERT_EQ(request.headers.size(), 1u) << "no token and no key";
    EXPECT_EQ(http_.header(0, "Accept"), "image/jpeg, image/png");
    EXPECT_EQ(http_.header(0, "Authorization"), "");
    EXPECT_EQ(request.timeout, std::chrono::seconds(15));
    EXPECT_TRUE(request.response_to_file);
    EXPECT_EQ(request.max_response_bytes, kCap);
    EXPECT_TRUE(request.body.empty());
    EXPECT_FALSE(request.file);
}

TEST_F(MediaDownload, ALocalFileFailureMayPass) {
    NoRoomClient client;
    google::HttpMediaDownloader downloader{client, limiter_};
    google::MediaDownload result;
    EXPECT_NO_THROW(result = await(downloader.download(std::string(kPhoto), kCap)));
    EXPECT_EQ(result.outcome, Outcome::failed);
    EXPECT_THAT(result.detail, StartsWith("local file:"));
    EXPECT_FALSE(result.file);
}

TEST_F(MediaDownload, AnAddressOfAnotherShapeIsNotDownloaded) {
    // The limiter here knows no media key: taking a slot would throw.
    core::RateLimiter unconfigured{io_.get_executor(), clock_};
    google::HttpMediaDownloader downloader{http_, unconfigured};
    for (const auto* address : {"https://lh3.googleusercontent.com/p/MADEUP1=s120", "https://lh3.googleusercontent.com/p/MADEUP1=s0",
                                "https://lh3.googleusercontent.com/a/x", "https://media.example.invalid/1.jpg",
                                "http://lh3.googleusercontent.com/p/MADEUP1",
                                "https://lh3.googleusercontent.com/p/MADEUP1?x", "https://lh3.googleusercontent.com:443/p/MADEUP1",
                                "https://LH3.googleusercontent.com/p/MADEUP1", "https://lh3.googleusercontent.com./p/MADEUP1",
                                "https://lh3.googleusercontent.com/p/MADE%55P1", "https://lh3.googleusercontent.com/p/a/b",
                                "https://lh1234.googleusercontent.com/p/MADEUP1", "not an address"}) {
        google::MediaDownload result;
        EXPECT_NO_THROW(result = await(downloader.download(address, kCap))) << address;
        EXPECT_EQ(result.outcome, Outcome::not_allowed) << address;
        EXPECT_FALSE(google::media_download_url(address)) << address;
    }
    EXPECT_TRUE(http_.requests.empty());
    EXPECT_TRUE(http_.refused.empty()) << "nothing was even offered to the client";
}

TEST_F(MediaDownload, A2xxIsAFile) {
    http_.reply(200, "\xFF\xD8\xFF made-up photo");
    const auto result = download();
    ASSERT_EQ(result.outcome, Outcome::downloaded);
    ASSERT_TRUE(result.file);
    EXPECT_EQ(result.file->bytes(), "\xFF\xD8\xFF made-up photo");
}

TEST_F(MediaDownload, GoneMeansThe403s404s410sAndRedirects) {
    for (const unsigned status : {403u, 404u, 410u, 301u, 302u}) {
        http_.reply(status, "");
        const auto result = download();
        EXPECT_EQ(result.outcome, Outcome::gone) << status;
        EXPECT_FALSE(result.file) << status;
        EXPECT_EQ(result.detail, std::format("HTTP {}", status));
    }
}

TEST_F(MediaDownload, EverythingElseMayPass) {
    for (const unsigned status : {429u, 500u, 503u, 400u, 401u}) {
        http_.reply(status, "");
        const auto result = download();
        EXPECT_EQ(result.outcome, Outcome::failed) << status;
        EXPECT_FALSE(result.file) << status;
        EXPECT_EQ(result.detail, std::format("HTTP {}", status));
    }
    http_.fail();
    const auto result = download();
    EXPECT_EQ(result.outcome, Outcome::failed);
    EXPECT_THAT(result.detail, StartsWith("network error: "));
    EXPECT_THAT(result.detail, Not(HasSubstr("googleusercontent")));
    EXPECT_THAT(result.detail, Not(HasSubstr("MADEUP1")));
}

TEST_F(MediaDownload, TooLargeStopsTheRead) {
    http_.reply(200, std::string(kCap + 1, 'x'));
    const auto over = download();
    EXPECT_EQ(over.outcome, Outcome::too_large);
    EXPECT_FALSE(over.file);
    http_.reply(200, std::string(kCap, 'x'));
    EXPECT_EQ(download().outcome, Outcome::downloaded) << "the cap itself is allowed";
}
