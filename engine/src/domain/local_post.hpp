// Local posts (FR-14, D-088): what a post on a Google Business Profile
// says, in the engine's spelling of Google's LocalPost. No I/O.
//
// LocalPostContent is the unit a person writes, edits and approves: the API
// takes it whole, the repository stores it, and an approval is accepted only
// for content equal to what is stored (D-088 point 3). The structs map to
// the schemas of the same names in api/openapi.yaml.
#pragma once

#include "core/clock.hpp"
#include "domain/image_info.hpp"
#include "domain/reply_checks.hpp"

#include <array>
#include <boost/describe/class.hpp>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace poni::domain {

// The kinds of post the engine writes. Google has one more, "alert", which only it makes.
inline constexpr std::array<std::string_view, 3> kPostTopicTypes{"standard", "event", "offer"};

// The post's button.
struct LocalPostCallToAction {
    std::string action_type;
    std::optional<std::string> url;
    static constexpr bool sent_whole = true;

    bool operator==(const LocalPostCallToAction&) const = default;
};
BOOST_DESCRIBE_STRUCT(LocalPostCallToAction, (), (action_type, url))

// Google's TimeInterval: days as "YYYY-MM-DD" and times as "HH:MM", in the
// business's own time. No time zone travels with it.
struct LocalPostSchedule {
    std::string start_date;
    std::string start_time;
    std::string end_date;
    std::string end_time;

    bool operator==(const LocalPostSchedule&) const = default;
};
BOOST_DESCRIBE_STRUCT(LocalPostSchedule, (), (start_date, start_time, end_date, end_time))

// Google repeats the post: "daily", "weekly" (on the weekday of the event's
// start) or "monthly" (on its day of the month).
struct LocalPostRecurrence {
    std::string frequency;
    std::optional<std::string> until;
    static constexpr bool sent_whole = true;

    bool operator==(const LocalPostRecurrence&) const = default;
};
BOOST_DESCRIBE_STRUCT(LocalPostRecurrence, (), (frequency, until))

struct LocalPostEvent {
    std::string title;
    LocalPostSchedule schedule;
    std::optional<LocalPostRecurrence> recurrence;
    static constexpr bool sent_whole = true;

    bool operator==(const LocalPostEvent&) const = default;
};
BOOST_DESCRIBE_STRUCT(LocalPostEvent, (), (title, schedule, recurrence))

struct LocalPostOffer {
    std::optional<std::string> coupon_code;
    std::optional<std::string> redeem_online_url;
    std::optional<std::string> terms_conditions;
    static constexpr bool sent_whole = true;

    bool operator==(const LocalPostOffer&) const = default;
};
BOOST_DESCRIBE_STRUCT(LocalPostOffer, (), (coupon_code, redeem_online_url, terms_conditions))

struct LocalPostContent {
    std::string topic_type;
    std::string summary;
    std::string language_code;
    std::optional<LocalPostCallToAction> call_to_action;
    std::optional<LocalPostEvent> event;
    std::optional<LocalPostOffer> offer;
    // Rows of local_post_media, in the order the post shows them (D-101).
    std::vector<std::int64_t> media_ids;
    std::optional<std::string> scheduled_time;

    // Travels whole, as the API answers with it (core/body.hpp), as do the parts above.
    static constexpr bool sent_whole = true;

    bool operator==(const LocalPostContent&) const = default;
};
BOOST_DESCRIBE_STRUCT(LocalPostContent, (),
                      (topic_type, summary, language_code, call_to_action, event, offer, media_ids, scheduled_time))

// Google's limits, learned from its own validation errors.
inline constexpr std::size_t kLocalPostSummaryMax = 1500;
inline constexpr std::size_t kLocalPostTitleMax = 58;
// Photos and videos of one post, mixed: what Google's own interface takes
// (D-101). Google's API documents no number.
inline constexpr std::size_t kLocalPostMediaMax = 10;

// The content as the engine stores it, or why it is not a post at all (the
// API answers 400 with that sentence). Text is trimmed, an optional string
// that is empty becomes none, and timestamps become canonical. What is
// refused here is structure: a kind the engine does not write ("alert"),
// parts that do not belong to the kind (an event on a "standard" post, a
// button on an offer), a button outside Google's six, a day or a time that
// is none, a text too long to be meant, more than kLocalPostMediaMax uploads
// or one of them twice. Limits that a person can still fix in a draft are
// checks, below.
std::expected<LocalPostContent, std::string> normalize_local_post(LocalPostContent content);

// A post's content fitted to what a draft can hold, and what was left out
// of it, each in words a staff member reads ("the time to publish at, which
// has passed").
struct DraftCopy {
    LocalPostContent content;
    std::vector<std::string> left_out;
};

// What a new draft takes from a post's content as the engine holds it now
// (D-094): an alert becomes an update, parts that do not belong to the kind
// go, a button outside the six goes, and a time to publish at that is not
// after `now` goes. Uploads (`media_ids`) are kept. The files a post shows
// at Google are the caller's (a copy brings Google's photos as new uploads,
// D-114). The result still goes through normalize_local_post, which may
// refuse a part longer than a draft takes.
DraftCopy fit_for_draft(LocalPostContent content, core::TimePoint now);

// Why a file a post shows at Google did not come along with its copy (D-114).
enum class MediaLeftOut { video, no_bucket, address, gone, not_an_image, too_small, too_large, too_narrow };
// Why a downloaded photo cannot be an upload, by the upload's own limits (image_info.hpp), or nothing.
std::optional<MediaLeftOut> photo_left_out(std::string_view bytes, const std::optional<ImageInfo>& info);
// One entry of a copy's "Left out" list. `position`: the file's place in what the post shows, from 1.
// `info`: the photo's size, for `too_narrow` only.
std::string media_left_out(MediaLeftOut why, std::size_t position, const std::optional<ImageInfo>& info = std::nullopt);

struct LocalPostCheckContext {
    core::TimePoint now;
    // Why one of the post's uploads can't be used, if one can't, naming it
    // when there are several ("file 3 of 5 (the photo): ..."): decided by
    // the caller, which knows the uploads and the bucket.
    std::optional<std::string> media_problem;
    // The content is an edit of a post that is at Google (D-099). Its time to
    // publish at and its repeat are the post's own, which an edit does not
    // send and cannot change, so scheduled_in_future and recurrence_end pass:
    // a post that was scheduled and is live has a time in the past. (The
    // caller gives a media_problem only for an upload that is not the post's.)
    bool edit_at_google = false;
};

// The checks an approval needs (D-088 point 10), on normalized content.
// A draft with a failed check is stored; it can't be approved.
CheckReport run_local_post_checks(const LocalPostContent& content, const LocalPostCheckContext& context);

// What the checks no_phone, no_email and no_handle would find in `text`, in
// words ("a phone number"); nothing if they would pass.
std::optional<std::string> contact_detail_in(std::string_view text);

// A language tag such as "en", "es-419" or "zh-Hant", as the check "language" reads it.
bool is_post_language_tag(std::string_view tag);

// ---- an edit of a post that is at Google (D-099) ------------------------------------------

// The fields of Google's LocalPost that an edit may change, by Google's names,
// in mask order. Twin of http::kLocalPostUpdateFields (a static_assert holds them equal).
inline constexpr std::array<std::string_view, 6> kLocalPostEditFields{"summary", "callToAction", "event",
                                                                      "offer",   "media",        "languageCode"};
// The same six, in the same order, by the API's names: what LocalPostEdit.fields lists.
inline constexpr std::array<std::string_view, 6> kLocalPostEditMembers{"summary", "call_to_action", "event",
                                                                       "offer",   "media",          "language_code"};
// The API's name of a field given by Google's ("callToAction" -> "call_to_action"); empty for a name that is none of the six.
std::string_view edit_member(std::string_view field);

// Why there is no mask for an edit.
struct EditObstacle {
    enum class Kind {
        // The post holds what a draft cannot (an alert, a button outside the six, an event without its dates).
        not_editable,
        // The edit differs in "topic_type", "scheduled_time" or "event.recurrence" (`member`).
        fixed_part,
        // `member` changed at Google since the edit was written (for "media", D-114).
        changed_at_google,
    };
    Kind kind = Kind::not_editable;
    std::string member;
    // A sentence for the person who asked.
    std::string message;
};

// The obstacle for `member` (an API name, as kLocalPostEditMembers has it)
// changed at Google since the edit was written, with the sentence that names it.
EditObstacle changed_at_google(std::string_view member);

// What an edit changes (D-099): the fields of kLocalPostEditFields, in that
// order, in which the normalized `edit` differs from `post`, the content the
// edit was written against, both as a draft holds them. "media" only when the
// upload lists differ (order counts, D-101). No mask for a change of kind,
// time or repeat (fixed_part), or for a post no draft can hold (not_editable).
std::expected<std::vector<std::string_view>, EditObstacle> local_post_edit_mask(const LocalPostContent& post, const LocalPostContent& edit);

// `now`, the post's content as it is, with the fields of
// local_post_edit_mask(base, edit) laid over it and nothing else: what the API
// shows as the edit's content and what a person approves (D-099).
LocalPostContent local_post_with_edit(const LocalPostContent& base, const LocalPostContent& edit, const LocalPostContent& now);

// The mask of the one PATCH (D-099): of local_post_edit_mask(base, edit), the
// fields `at_google` does not have yet. A field Google holds differently from
// both edit and base changed there since: changed_at_google, no mask.
std::expected<std::vector<std::string_view>, EditObstacle> local_post_edit_request(const LocalPostContent& base, const LocalPostContent& edit,
                                                                                 const LocalPostContent& at_google);

// Of `fields` (Google's names, a mask that was sent), those in which
// `answer`, the post as Google returned it afterwards, does not say what
// `sent` says. Each field is compared on its own, so nothing else about the
// answer counts; "media" is left out, because Google answers with addresses
// of its own, which say nothing about which file they came from.
std::vector<std::string_view> edit_fields_not_shown(const LocalPostContent& sent, const std::vector<std::string_view>& fields,
                                                    const LocalPostContent& answer);

}  // namespace poni::domain
