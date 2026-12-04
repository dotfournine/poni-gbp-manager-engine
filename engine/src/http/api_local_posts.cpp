// The local posts part of the dashboard's API (FR-14, D-088): the posts a
// business publishes on its Google Business Profile. Paths, parameters and
// bodies are defined in api/openapi.yaml; change that file first.
//
// Every route here needs a signed-in person. A post reaches Google in one
// way: the approval of a signed-in person, which carries the content that
// person read (D-088 point 3). A post that is at Google is changed there in
// one way too: the approval of an edit of it, which carries the edit's
// content as that person read it (D-099).
//
// The last three routes are the help with writing one (D-088 point 11): what
// customers praised lately, from the stored analysis, and the model's ideas
// and texts, which are asked for by a person, stored nowhere and published
// by nothing.

#include "connectors/google/media.hpp"
#include "connectors/storage/store.hpp"
#include "core/crypto.hpp"
#include "core/etag.hpp"
#include "core/log.hpp"
#include "core/text.hpp"
#include "db/audit.hpp"
#include "db/database.hpp"
#include "db/repo_local_posts.hpp"
#include "db/repo_post_help.hpp"
#include "db/repo_catalog.hpp"
#include "domain/image_info.hpp"
#include "domain/video_info.hpp"
#include "http/api.hpp"
#include "http/api_support.hpp"
#include "jobs/local_posts.hpp"
#include "jobs/post_advisor.hpp"

#include <boost/describe/class.hpp>
#include <boost/json/object.hpp>

#include <chrono>
#include <expected>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace poni::http {

namespace asio = boost::asio;
using boost::beast::http::verb;
using namespace api_support;

namespace {

struct RejectionBody {
    std::optional<std::string> reason;
};
BOOST_DESCRIBE_STRUCT(RejectionBody, (), (reason))

// Every member is sent, the title as null where there is none.
struct DraftRequestBody {
    std::string topic_type;
    std::string language_code;
    std::string brief;
    std::string summary;
    std::optional<std::string> title;
    static constexpr bool sent_whole = true;
};
BOOST_DESCRIBE_STRUCT(DraftRequestBody, (), (topic_type, language_code, brief, summary, title))

// LocalPostEditRequest: what the post should say. The post as the person saw it is the If-Match.
struct EditRequestBody {
    domain::LocalPostContent content;
};
BOOST_DESCRIBE_STRUCT(EditRequestBody, (), (content))

// The limits of LocalPostSuggestionRequest, in code points.
constexpr std::size_t kBriefMax = 2000;
constexpr std::size_t kCurrentTextMax = 6000;
constexpr std::size_t kCurrentTitleMax = 200;


// The Google mock has no posts: nothing that would call Google about them is started.
Response unavailable() {
    return Response::error(409, "local_posts_unavailable",
                           "The engine works against the Google mock, which has no local posts. They need a real Google account.");
}

// A name for an uploaded file in the public bucket that nobody can guess: p/<32 random bytes>.<ext>.
std::string new_object_name(std::string_view extension) {
    return std::format("p/{}.{}", core::base64url_encode(core::random_bytes(32)), extension);
}

// The record of a photo that passed the upload's checks, without its object's name.
repo::NewLocalPostMedia photo_record(std::string_view bytes, const domain::ImageInfo& info) {
    return {.object_name = {},
            .format = "photo",
            .content_type = info.content_type,
            .bytes = static_cast<std::int64_t>(bytes.size()),
            .width = info.width,
            .height = info.height,
            .duration_ms = std::nullopt};
}

// A copy starts no download of Google's photos once this has passed since its first (D-114): with the
// download's own deadlines, a copy answers within about two minutes.
constexpr auto kCopyDownloadsWithin = std::chrono::seconds(60);

Response media_unavailable(std::string_view message) { return Response::error(502, "local_post_media_unavailable", message); }

// What a copy brings of the photos a post shows at Google, put into the public bucket, and what of
// those files it leaves out, each named (D-114).
struct GooglePhotos {
    std::vector<repo::NewLocalPostMedia> brought;
    std::vector<std::string> left_out;
};

// Downloads Google's photos one after another, in order, outside any transaction, and puts each that
// passes the upload's checks into the bucket exactly as Google served it. A failure that may pass is
// the answer that stops the copy: nothing is recorded, and what was already put stays in the bucket
// without a row, as after an upload whose transaction fails.
asio::awaitable<std::expected<GooglePhotos, Response>> bring_google_photos(std::vector<model::LocalPostMediaItem> items,
                                                                          storage::ObjectStore* public_store,
                                                                          google::MediaDownloader& media, const core::Clock& clock) {
    using domain::MediaLeftOut;
    using Outcome = google::MediaDownload::Outcome;
    GooglePhotos out;
    const auto started = clock.now();
    std::size_t position = 0;
    for (const auto& item : items) {
        ++position;
        // Google gives a still of a video, not the video.
        if (item.format == "video") {
            out.left_out.push_back(domain::media_left_out(MediaLeftOut::video, position));
            continue;
        }
        if (!public_store) {
            out.left_out.push_back(domain::media_left_out(MediaLeftOut::no_bucket, position));
            continue;
        }
        if (clock.now() - started > kCopyDownloadsWithin) {
            log::warn("a copy's downloads of Google's photos ran too long", {{"photo", position}});
            co_return std::unexpected(media_unavailable("A photo of the post could not be downloaded from Google just now. No copy was made; try again."));
        }
        const auto download = co_await media.download(item.url, domain::kPhotoMaxBytes);
        std::optional<MediaLeftOut> why;
        switch (download.outcome) {
            case Outcome::not_allowed: why = MediaLeftOut::address; break;
            case Outcome::gone: why = MediaLeftOut::gone; break;
            case Outcome::too_large: why = MediaLeftOut::too_large; break;
            case Outcome::failed:
                // The detail is a status or a network error, never the address.
                log::warn("a photo of a post could not be downloaded from Google", {{"photo", position}, {"error", download.detail}});
                co_return std::unexpected(media_unavailable("A photo of the post could not be downloaded from Google just now. No copy was made; try again."));
            case Outcome::downloaded: break;
        }
        // What the file is, from its own bytes, and whether an upload would take it.
        const auto bytes = download.file ? download.file->bytes() : std::string_view{};
        const auto info = domain::inspect_image(bytes);
        if (!why) why = domain::photo_left_out(bytes, info);
        if (why) {
            out.left_out.push_back(domain::media_left_out(*why, position, info));
            continue;
        }
        auto record = photo_record(bytes, *info);
        record.object_name = new_object_name(info->extension);
        // The bytes as Google served them, from the file they were read into: nothing is resized or converted.
        std::string failure;
        try {
            const auto stored = co_await public_store->put({.name = record.object_name, .content_type = record.content_type, .file = download.file});
            if (!stored) failure = stored.error().message;
        } catch (const std::exception& e) {
            failure = e.what();
        }
        if (!failure.empty()) {
            log::warn("a photo of a post from Google could not be stored", {{"photo", position}, {"error", failure}});
            co_return std::unexpected(media_unavailable("A photo of the post could not be stored. No copy was made; try again."));
        }
        out.brought.push_back(std::move(record));
    }
    co_return out;
}

// A copy in three steps (D-114): the source as a snapshot, Google's photos downloaded and stored outside
// any transaction, then their uploads and the draft in one transaction, or nothing.
asio::awaitable<Response> copy_post(const Api& api, const Request& request, std::int64_t id, storage::ObjectStore* public_store,
                                    google::MediaDownloader& media) {
    auto source = co_await api.query([id, now = api.clock.now()](pqxx::work& tx) { return repo::copy_source(tx, id, now); });
    if (!source) co_return respond(source.error());
    GooglePhotos photos;
    // A post with uploads shares them, whatever Google shows of it now.
    if (!source->has_uploads && !source->google_media.empty()) {
        auto brought = co_await bring_google_photos(source->google_media, public_store, media, api.clock);
        if (!brought) co_return std::move(brought.error());
        photos = std::move(*brought);
    }
    const std::string media_base = public_store ? public_store->base_url() : std::string{};
    co_return respond(co_await api.change(request, [id, source = std::move(*source), photos = std::move(photos), media_base](pqxx::work& tx,
                                                                                                                             audit::Writer& audit) {
        return repo::copy_local_post(tx, audit, id, source, photos.brought, photos.left_out, media_base);
    }), 201);
}

// A post's ETag covers its content, what its PUT sets (D-108), and is what an edit of a post at Google is
// saved against: the refresh of one post answers with it too. The approvals need none.
constexpr auto post_etag = [](const model::LocalPost& post) { return core::etag(repo::editable(post)); };

// One post read from Google now, for a person (D-114 point 3): the target and the read outside any
// transaction, then what the read proved stored in that person's name. Nothing is written to Google.
asio::awaitable<Response> refresh_post(const Api& api, const Request& request, std::int64_t id, std::string media_base,
                                       jobs::LocalPosts& local_posts) {
    if (api.options.google_mock) {
        // The mock has no posts, so nothing is read. A post that does not exist is a 404 all the same.
        const bool exists = co_await api.query([id](pqxx::work& tx) { return repo::get_local_post(tx, id, {}).has_value(); });
        if (!exists) co_return not_found("local post");
        co_return unavailable();
    }
    auto target = co_await api.query([id, media_base](pqxx::work& tx) { return repo::local_post_refresh_target(tx, id, media_base); });
    if (!target) co_return respond(target.error());
    // Removed already: Google is not asked again.
    if (const auto* removed = std::get_if<model::LocalPost>(&*target)) co_return respond_tagged(repo::Result<model::LocalPost>(*removed), post_etag);
    auto read = co_await local_posts.read_one(std::get<gbp::LocalPostName>(*target));
    if (!read.error.empty()) {
        // Google's own words stay in the log.
        log::warn("a local post could not be read for a person", {{"local_post_id", id}, {"error", read.error}});
        co_return respond(repo::unavailable("local_post_unreadable",
                                            "Google could not be asked about the post just now, or its answers do not show whether it is "
                                            "still there. Nothing was changed; try again.")
                              .error());
    }
    co_return respond_tagged(co_await api.change(request, [id, read = std::move(read), media_base](pqxx::work& tx, audit::Writer& audit) {
        return repo::store_local_post_refresh(tx, audit, id, read.post, read.gone, media_base);
    }), post_etag);
}

}  // namespace

void add_local_post_routes(Router& router, const Api& api, storage::ObjectStore* public_store, jobs::PostAdvisor& advisor,
                           google::MediaDownloader& media, jobs::LocalPosts& local_posts) {
    // Where an uploaded photo is read from: the public bucket's address.
    // Where an uploaded photo of a local post is read from; empty without the bucket.
    const std::string media_base = public_store ? public_store->base_url() : std::string{};

    router.add(verb::get, "/api/local-posts", {Access::user, "local_posts.list"},
               [api, media_base](const Request& request) -> asio::awaitable<Response> {
                   const QueryParams query(request.query);
                   repo::LocalPostFilter filter;
                   bool bad = false;
                   filter.location_id = query.integer("location_id", bad);
                   read_choices(query, "status", repo::kLocalPostStatuses, filter.statuses, bad);
                   read_choices(query, "google_state", repo::kLocalPostGoogleStateFilter, filter.google_states, bad);
                   if (const auto order = query.get("order")) {
                       if (*order != "asc" && *order != "desc") bad = true;
                       filter.descending = *order == "desc";
                   }
                   if (!read_page(query, filter.page, bad)) co_return bad_query();
                   co_return ok(co_await api.query([filter, media_base](pqxx::work& tx) { return repo::list_local_posts(tx, filter, media_base); }));
               });

    add_get_by_id(
        router, api, "/api/local-posts/{id}", "local_posts.read", "local post",
        [media_base](pqxx::work& tx, std::int64_t id) { return repo::get_local_post(tx, id, media_base); }, post_etag);

    // A new draft. Nothing goes to Google until a person approves it.
    router.add(verb::post, "/api/locations/{id}/local-posts", {Access::user, "local_posts.create"},
               [api, media_base](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   if (api.options.google_mock) co_return unavailable();
                   const auto body = body_as<domain::LocalPostContent>(request);
                   if (!body) co_return body.error();
                   co_return respond(co_await api.change(request, [id = *id, content = *body, media_base](pqxx::work& tx, audit::Writer& audit) {
                       return repo::create_local_post(tx, audit, id, content, media_base);
                   }), 201);
               });

    router.add(verb::put, "/api/local-posts/{id}/content", {Access::user, "local_posts.update"},
               [api, media_base](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   const auto body = body_as<domain::LocalPostContent>(request);
                   if (!body) co_return body.error();
                   co_return respond_tagged(co_await api.change_if_match(
                                                request, [id = *id](pqxx::work& tx) { return repo::current_local_post_etag(tx, id); },
                                                [id = *id, content = *body, media_base](pqxx::work& tx, audit::Writer& audit) {
                                                    return repo::edit_local_post(tx, audit, id, content, media_base);
                                                }),
                                            post_etag);
               });

    // Only what Google never had: a draft or a rejected one (D-094). Nothing at Google is touched.
    router.add(verb::delete_, "/api/local-posts/{id}", {Access::user, "local_posts.delete"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   co_return respond(co_await api.change_if_match(
                                         request, [id = *id](pqxx::work& tx) { return repo::current_local_post_etag(tx, id); },
                                         [id = *id](pqxx::work& tx, audit::Writer& audit) { return repo::delete_local_post(tx, audit, id); }),
                                     Response::no_content());
               });

    // An edit of a post that is at Google (D-099): written, replaced and discarded here, and nothing goes
    // to Google before a person approves it. Like the routes that send a post, the two that lead to a
    // request are not offered against the mock.
    router.add(verb::put, "/api/local-posts/{id}/edit", {Access::user, "local_posts.write_edit"},
               [api, media_base](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   if (api.options.google_mock) co_return unavailable();
                   const auto body = body_as<EditRequestBody>(request);
                   if (!body) co_return body.error();
                   co_return respond_tagged(co_await api.change_if_match(
                                                request, [id = *id](pqxx::work& tx) { return repo::current_local_post_etag(tx, id); },
                                                [id = *id, content = body->content, media_base](pqxx::work& tx, audit::Writer& audit) {
                                                    return repo::write_local_post_edit(tx, audit, id, content, media_base);
                                                }),
                                            post_etag);
               });

    router.add(verb::delete_, "/api/local-posts/{id}/edit", {Access::user, "local_posts.discard_edit"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   co_return respond(co_await api.change(request, [id = *id](pqxx::work& tx, audit::Writer& audit) {
                       return repo::discard_local_post_edit(tx, audit, id);
                   }), Response::no_content());
               });

    // The only way a post that is at Google is changed there: the body is the edit's content as the person read it.
    router.add(verb::post, "/api/local-posts/{id}/edit/approve", {Access::user, "local_posts.approve_edit"},
               [api, media_base](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   if (api.options.google_mock) co_return unavailable();
                   const auto body = body_as<domain::LocalPostContent>(request);
                   if (!body) co_return body.error();
                   co_return respond(co_await api.change(request, [id = *id, content = *body, media_base](pqxx::work& tx, audit::Writer& audit) {
                       return repo::approve_local_post_edit(tx, audit, id, content, media_base);
                   }), 202);
               });

    // A new draft from any post, also one made at Google (D-094), which brings Google's photos as new
    // uploads (D-114). Like writing one, it is not offered against the mock; nothing goes to Google's
    // APIs and nothing is queued.
    router.add(verb::post, "/api/local-posts/{id}/copy", {Access::user, "local_posts.copy"},
               [api, public_store, &media](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   if (api.options.google_mock) co_return unavailable();
                   co_return co_await copy_post(api, request, *id, public_store, media);
               });

    // One post read from Google now, when a person opens it (D-114 point 3). It differs from the location's
    // refresh below, which queues a read of every post; neither writes anything to Google.
    router.add(verb::post, "/api/local-posts/{id}/refresh", {Access::user, "local_posts.refresh_one"},
               [api, media_base, &local_posts](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   co_return co_await refresh_post(api, request, *id, media_base, local_posts);
               });

    // The only way a local post reaches Google: the body is the content the person read.
    router.add(verb::post, "/api/local-posts/{id}/approve", {Access::user, "local_posts.approve"},
               [api, media_base](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   if (api.options.google_mock) co_return unavailable();
                   const auto body = body_as<domain::LocalPostContent>(request);
                   if (!body) co_return body.error();
                   co_return respond(co_await api.change(request, [id = *id, content = *body, media_base](pqxx::work& tx, audit::Writer& audit) {
                       return repo::approve_local_post(tx, audit, id, content, media_base);
                   }), 202);
               });

    router.add(verb::post, "/api/local-posts/{id}/reject", {Access::user, "local_posts.reject"},
               [api, media_base](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   // The body, and the reason in it, are optional.
                   const auto body = optional_body_as<RejectionBody>(request);
                   if (!body) co_return body.error();
                   const std::string reason = body->reason.value_or("");
                   co_return respond(co_await api.change(request, [id = *id, reason, media_base](pqxx::work& tx, audit::Writer& audit) {
                       return repo::reject_local_post(tx, audit, id, reason, media_base);
                   }));
               });

    // Deleting at Google: any post Google has, also one made in its own interface. It works while posting is off.
    router.add(verb::post, "/api/local-posts/{id}/remove", {Access::user, "local_posts.remove"},
               [api, media_base](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("local post");
                   if (api.options.google_mock) co_return unavailable();
                   co_return respond(co_await api.change(request, [id = *id, media_base](pqxx::work& tx, audit::Writer& audit) {
                       return repo::request_local_post_removal(tx, audit, id, media_base);
                   }), 202);
               });

    // A photo or a video for posts: the body is the file. It goes into the public bucket exactly as
    // it was uploaded, under a name nobody can guess, because Google takes a post's media only from
    // a public address (D-088 point 9, D-090). The route's own body limit is the largest video
    // Google takes; a photo's own limit is checked below. The server has put the file on disk
    // (request.file, D-101): it is read through its mapping and sent to the bucket from there.
    // A post with several files uploads them one by one, each with a request of its own.
    router.add(verb::post, "/api/local-post-media", {Access::user, "local_posts.upload_media", domain::kVideoMaxBytes},
               [api, public_store](Request& request) -> asio::awaitable<Response> {
                   if (api.options.google_mock) co_return unavailable();
                   if (!public_store) {
                       co_return Response::error(409, "no_public_bucket",
                                                 "The engine has no public bucket (PONI_PUBLIC_BUCKET), so a post can have no photo or video.");
                   }
                   // What the file says it is, from its own bytes: the Content-Type header is the browser's guess.
                   // The server put the body on disk: a request without a file has no bytes.
                   const auto bytes = request.file ? request.file->bytes() : std::string_view{};
                   repo::NewLocalPostMedia media;
                   std::string extension;
                   if (domain::looks_like_video(bytes)) {
                       const auto info = domain::inspect_video(bytes);
                       if (const auto problem = domain::video_problem(bytes, info)) co_return invalid(*problem);
                       media = {.object_name = {},
                                .format = "video",
                                .content_type = info->content_type,
                                .bytes = static_cast<std::int64_t>(bytes.size()),
                                .width = info->width,
                                .height = info->height,
                                .duration_ms = info->duration_ms};
                       extension = info->extension;
                   } else {
                       const auto info = domain::inspect_image(bytes);
                       if (!info) co_return invalid("The file is neither a JPG or PNG photo nor an MP4 or QuickTime video.");
                       if (const auto problem = domain::photo_problem(bytes, info)) co_return invalid(*problem);
                       media = photo_record(bytes, *info);
                       extension = info->extension;
                   }
                   media.object_name = new_object_name(extension);
                   // The bytes as they came: nothing is resized, converted or stripped.
                   std::string failure;
                   try {
                       // The file is given to the store as the server put it on disk, not copied.
                       const auto stored =
                           co_await public_store->put({.name = media.object_name, .content_type = media.content_type, .file = std::move(request.file)});
                       if (!stored) failure = stored.error().message;
                   } catch (const std::exception& e) {
                       failure = e.what();
                   }
                   if (!failure.empty()) {
                       log::warn("a post's photo or video could not be stored", {{"error", failure}});
                       co_return Response::error(502, "storage_failed", "The file could not be put into the public bucket. Nothing was recorded.");
                   }
                   const auto base = public_store->base_url();
                   co_return ok(co_await api.change(request, [media, base](pqxx::work& tx, audit::Writer& audit) {
                       return repo::create_local_post_media(tx, audit, media, base);
                   }), 201);
               });

    // "Refresh": the read that otherwise runs once an hour, for one location, now.
    router.add(verb::post, "/api/locations/{id}/local-posts/refresh", {Access::user, "local_posts.refresh"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   if (api.options.google_mock) {
                       // Nothing is queued against the mock. A location that does not exist is a 404 all the same.
                       const bool exists = co_await api.query(
                           [id = *id, now = api.clock.now()](pqxx::work& tx) { return repo::get_location(tx, id, now).has_value(); });
                       if (!exists) co_return not_found("location");
                       co_return unavailable();
                   }
                   co_return respond(co_await api.change(request, [id = *id](pqxx::work& tx, audit::Writer& audit) {
                       return repo::request_local_posts_sync(tx, audit, id);
                   }), enqueued());
               });

    // What customers praised lately: counted from the stored analysis, without a model and without Google.
    router.add(verb::get, "/api/locations/{id}/review-highlights", {Access::user, "local_posts.highlights"},
               [api](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   co_return respond(co_await api.query([id = *id, now = api.clock.now()](pqxx::work& tx) -> std::optional<model::ReviewHighlights> {
                       const auto help = repo::load_post_help(tx, id, now);
                       if (!help) return std::nullopt;
                       return repo::review_highlights(*help);
                   }), "location");
               });

    // The model, asked by a person. Nothing is stored and nothing changes, so there is no audit entry:
    // the call itself is in llm_calls, with the location.
    router.add(verb::post, "/api/locations/{id}/local-post-ideas", {Access::user, "local_posts.suggest_ideas"},
               [api, &advisor](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   if (api.options.google_mock) co_return unavailable();
                   co_return respond(co_await advisor.ideas(*id));
               });

    router.add(verb::post, "/api/locations/{id}/local-post-suggestions", {Access::user, "local_posts.suggest_text"},
               [api, &advisor](const Request& request) -> asio::awaitable<Response> {
                   const auto id = path_id(request);
                   if (!id) co_return not_found("location");
                   const auto body = body_as<DraftRequestBody>(request);
                   if (!body) co_return body.error();
                   domain::PostDraftRequest asked{.topic_type = body->topic_type,
                                                  .language_code = std::string(text::trim(body->language_code)),
                                                  .brief = std::string(text::trim(body->brief)),
                                                  .summary = std::string(text::trim(body->summary)),
                                                  .title = std::nullopt};
                   if (body->title && !text::trim(*body->title).empty()) asked.title = std::string(text::trim(*body->title));
                   if (!std::ranges::contains(domain::kPostTopicTypes, std::string_view(asked.topic_type))) {
                       co_return invalid("The kind of post must be standard, event or offer.");
                   }
                   // The tag goes into the model's instructions: only what a language tag is made of.
                   if (!domain::is_post_language_tag(asked.language_code)) {
                       co_return invalid("The language must be a tag such as en or zh-Hant.");
                   }
                   if (asked.brief.empty() && asked.summary.empty()) co_return invalid("Say what the post is about, or give a text to improve.");
                   if (text::length(asked.brief) > kBriefMax || text::length(asked.summary) > kCurrentTextMax ||
                       text::length(asked.title.value_or("")) > kCurrentTitleMax) {
                       co_return invalid("The brief or the text is too long.");
                   }
                   if (api.options.google_mock) co_return unavailable();
                   co_return respond(co_await advisor.draft(*id, std::move(asked)));
               });
}

}  // namespace poni::http
