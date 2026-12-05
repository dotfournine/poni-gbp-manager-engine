-- The whole schema, in one file (D-117). Until the first deploy this file is
-- edited in place and a development database is made again from it; after
-- that an applied migration is never edited and the next one is 0002.
--
-- Times come from the engine's clock: no column defaults to now(). The
-- knowledge base (kb_*) is written by `poni-tools seed` only (D-078); nothing
-- here puts a row in it. Lists of plain values are arrays, never jsonb, and
-- hold no NULL (D-107). jsonb holds what Google or a model sent, a snapshot
-- kept for the record, a local post's content (D-088 point 14) and a few
-- documents that are read and written whole (D-118).

-- ---- value types ---------------------------------------------------------------
--
-- Each list of allowed values is written once, here. A domain is its base
-- type everywhere else (to_jsonb, libpqxx, psycopg), so the engine reads and
-- writes these columns as plain text and arrays.

-- A list of plain values: no NULL in it.
CREATE DOMAIN text_list AS text[] CHECK (array_position(VALUE, NULL) IS NULL);

-- The languages replies are written in.
CREATE DOMAIN reply_language AS text CHECK (VALUE IN ('en', 'zh', 'es'));
CREATE DOMAIN reply_languages AS text[] CHECK (cardinality(VALUE) > 0 AND VALUE <@ ARRAY['en', 'zh', 'es']);
CREATE DOMAIN chinese_variant AS text CHECK (VALUE IN ('zh-CN', 'zh-HK', 'zh-TW'));
CREATE DOMAIN english_variant AS text CHECK (VALUE IN ('en-US', 'en-CA'));

-- A time of day as a person types it, "09:00", or '' for none. It stays text
-- because a settings bundle is read as to_jsonb of its row straight into its
-- domain type (repo_settings), which holds the same string.
CREATE DOMAIN clock_time AS text CHECK (VALUE ~ '^(([01][0-9]|2[0-3]):[0-5][0-9])?$');

-- A model's temperature (D-074).
CREATE DOMAIN temperature AS double precision CHECK (VALUE BETWEEN 0 AND 2);

-- Why the engine paused auto reply, for a location or for all (D-110).
CREATE DOMAIN auto_reply_pause_reason AS text CHECK (VALUE IN ('checks_failing', 'post_unconfirmed', 'post_refused'));

-- A location's go-live status, the engine's own (D-126).
CREATE DOMAIN go_live_status AS text CHECK (VALUE IN ('passed', 'failed', 'pending', 'running'));

-- A task that asks a model (D-059 point 3, D-119): its provider and model are one row
-- of ai_task_models, and its calls are counted in llm_calls.
CREATE DOMAIN llm_task AS text CHECK (VALUE IN ('analyzer', 'generator', 'judge', 'summary', 'posts'));

-- What a report is made as, and of (D-111).
CREATE DOMAIN report_format AS text CHECK (VALUE IN ('html', 'pdf'));
CREATE DOMAIN report_sections AS text[] CHECK (
    cardinality(VALUE) > 0
    AND VALUE <@ ARRAY['summary', 'at_a_glance', 'reviews', 'topics', 'employee_recognition', 'highlights', 'visibility']);

-- ---- people and sessions ---------------------------------------------------------

-- A person who signed in, or whom a signed-in person made a user from the
-- Workspace directory before their first sign-in (D-106 point 8): then
-- last_login_at is null. Only the staff check writes status and
-- role_account (D-106); until its first run every user is taken for a
-- person. Only the staff check and the initial admin's sign-in write role
-- (D-127).
CREATE TABLE users (
    id            bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    google_sub    text        NOT NULL UNIQUE,
    email         text        NOT NULL,
    name          text        NOT NULL DEFAULT '',
    picture_url   text,
    status        text        NOT NULL DEFAULT 'active' CHECK (status IN ('active', 'disabled')),
    role          text        NOT NULL DEFAULT 'staff' CONSTRAINT users_role_is_admin_or_staff CHECK (role IN ('admin', 'staff')),
    created_at    timestamptz NOT NULL,
    last_login_at timestamptz,
    role_account  boolean     NOT NULL DEFAULT false
);

-- A session is known by the hash of its token only, and is of one kind for
-- good (D-095): the dashboard's, which a browser holds as a cookie, or the
-- phone app's, sent as a bearer token. The CSRF token guards the cookie, so
-- only a browser session has one; an app session has none at all, rather
-- than an empty one that a request without the header would equal.
CREATE TABLE sessions (
    token_hash   text        PRIMARY KEY,
    user_id      bigint      NOT NULL REFERENCES users (id),
    kind         text        NOT NULL CHECK (kind IN ('browser', 'app')),
    csrf_token   text,
    created_at   timestamptz NOT NULL,
    last_seen_at timestamptz NOT NULL,
    expires_at   timestamptz NOT NULL,
    user_agent   text        NOT NULL DEFAULT '',
    ip           text        NOT NULL DEFAULT '',
    CONSTRAINT sessions_csrf_token_by_kind
        CHECK (CASE kind WHEN 'browser' THEN csrf_token IS NOT NULL AND csrf_token <> '' ELSE csrf_token IS NULL END)
);
CREATE INDEX sessions_user_idx ON sessions (user_id);
CREATE INDEX sessions_expires_idx ON sessions (expires_at);

-- The one-time code a sign-in of the app ends with, known by its hash only.
-- It is exchanged for a token within a minute, with the PKCE verifier whose
-- S256 challenge started the sign-in; the exchange deletes the row.
CREATE TABLE app_sign_in_codes (
    code_hash      text        PRIMARY KEY,
    user_id        bigint      NOT NULL REFERENCES users (id),
    code_challenge text        NOT NULL,
    -- For the audit entry of the session the code becomes.
    first_sign_in  boolean     NOT NULL,
    expires_at     timestamptz NOT NULL
);

-- A device is the APNs token an app session gave (D-097): it lives as long
-- as that session, so signing out, a session that ends and a user who is
-- disabled stop its pushes. One per session; a token belongs to one session
-- at a time (a shared phone changes hands). The token is the lower-case hex
-- APNs hands the app. Only an app session registers one, which the code checks.
CREATE TABLE devices (
    id                 bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    session_token_hash text        NOT NULL UNIQUE REFERENCES sessions (token_hash) ON DELETE CASCADE,
    apns_token         text        NOT NULL UNIQUE CHECK (apns_token ~ '^([0-9a-f]{2}){32,100}$'),
    app_version        text        NOT NULL,
    created_at         timestamptz NOT NULL,
    updated_at         timestamptz NOT NULL
);

-- ---- the engine's own state ---------------------------------------------------------

-- Encrypted secrets (D-100 point 5): the refresh tokens of the three connected
-- accounts (D-106 point 2). account_email is the verified email claim of the
-- ID token of the connection's own code exchange (D-100), replaced with the
-- token on every connection.
CREATE TABLE credentials (
    name          text        PRIMARY KEY CHECK (name IN ('gbp', 'gmail', 'workspace')),
    ciphertext    text        NOT NULL,
    key_id        text        NOT NULL,
    created_at    timestamptz NOT NULL,
    updated_at    timestamptz NOT NULL,
    account_email text
);

-- What the status page shows for each outside service. last_message_at is
-- Pub/Sub's last message; detail holds the counts of the last run, for
-- whoever looks at the database, and the engine reads nothing from it.
CREATE TABLE integration_status (
    name            text        PRIMARY KEY CHECK (name IN ('gbp_token', 'email', 'workspace', 'location_discovery',
                                                            'pubsub', 'push', 'llm')),
    last_ok_at      timestamptz,
    last_error      text,
    last_error_at   timestamptz,
    last_message_at timestamptz,
    detail          jsonb       NOT NULL DEFAULT '{}' CHECK (jsonb_typeof(detail) = 'object'),
    updated_at      timestamptz NOT NULL
);

-- One row. Posting and email sending are off until a person switches them on
-- (D-066); the engine only ever pauses auto reply (D-110). google_target is
-- written at the engine's first start (D-087).
CREATE TABLE system_settings (
    id                      boolean                 PRIMARY KEY DEFAULT true CHECK (id),
    posting_enabled         boolean                 NOT NULL DEFAULT false,
    email_sending_enabled   boolean                 NOT NULL DEFAULT false,
    updated_at              timestamptz             NOT NULL,
    auto_reply_paused_at    timestamptz,
    auto_reply_pause_reason auto_reply_pause_reason,
    auto_reply_pause_detail text,
    auto_reply_resumed_at   timestamptz,
    google_target           text                    CHECK (google_target IN ('google', 'mock')),
    CONSTRAINT system_settings_auto_reply_pause_check CHECK ((auto_reply_paused_at IS NULL) = (auto_reply_pause_reason IS NULL))
);

-- The AI settings (D-119): one row of what the pipeline does, and one row per
-- task of the model it asks (D-059). Neither holds a default: `poni-tools seed`
-- writes both from the knowledge base's defaults when they have no row, and
-- never changes a row that is there. The engine refuses to start without them.
-- request_extras is passed to each provider as it is; the writer's temperature
-- is a location's reply setting.
CREATE TABLE ai_settings (
    id                         boolean     PRIMARY KEY DEFAULT true CHECK (id),
    enabled                    boolean     NOT NULL,
    analyzer_temperature       temperature NOT NULL,
    analyzer_send_temperature  boolean     NOT NULL,
    generator_send_temperature boolean     NOT NULL,
    max_output_tokens          integer     NOT NULL CHECK (max_output_tokens BETWEEN 100 AND 8000),
    request_extras             jsonb       NOT NULL CHECK (jsonb_typeof(request_extras) = 'object'),
    batch_size                 integer     NOT NULL CHECK (batch_size BETWEEN 0 AND 100),
    updated_at                 timestamptz NOT NULL
);

CREATE TABLE ai_task_models (
    task     llm_task PRIMARY KEY,
    provider text     NOT NULL CHECK (provider ~ '^[a-z][a-z0-9_]*$'),
    model    text     NOT NULL CHECK (btrim(model) <> '')
);

-- The job queue: at-least-once delivery, an idempotency key per kind.
CREATE TABLE jobs (
    id              bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    kind            text        NOT NULL,
    payload         jsonb       NOT NULL DEFAULT '{}',
    status          text        NOT NULL DEFAULT 'queued' CHECK (status IN ('queued', 'running', 'succeeded', 'failed')),
    run_at          timestamptz NOT NULL,
    attempts        integer     NOT NULL DEFAULT 0,
    max_attempts    integer     NOT NULL DEFAULT 5 CHECK (max_attempts >= 1),
    idempotency_key text,
    locked_at       timestamptz,
    locked_by       text,
    last_error      text,
    created_at      timestamptz NOT NULL,
    updated_at      timestamptz NOT NULL,
    finished_at     timestamptz
);
CREATE INDEX jobs_ready_idx ON jobs (run_at, id) WHERE status = 'queued';
CREATE INDEX jobs_running_idx ON jobs (locked_at) WHERE status = 'running';
CREATE INDEX jobs_finished_idx ON jobs (finished_at) WHERE status = 'succeeded';
CREATE UNIQUE INDEX jobs_idempotency_key_idx ON jobs (kind, idempotency_key) WHERE idempotency_key IS NOT NULL;

-- ---- clients and locations (D-102) ------------------------------------------------

-- A client only groups locations: a name, its email addresses, its account
-- manager, notes and an archived flag. The addresses are bookkeeping: nothing
-- sends to them (D-102 point 11). The account manager is a person of PONI's
-- Workspace directory, as the directory named them when they were chosen; no
-- user row is needed, and nothing but people reads it (D-102 point 12).
CREATE TABLE clients (
    id                    bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name                  text        NOT NULL CHECK (btrim(name) <> ''),
    contact_name          text        NOT NULL CHECK (btrim(contact_name) <> ''),
    email                 text        NOT NULL CHECK (email <> ''),
    additional_emails     text_list   NOT NULL DEFAULT '{}' CHECK (cardinality(additional_emails) <= 20),
    account_manager_email text        NOT NULL CHECK (account_manager_email <> ''),
    account_manager_name  text        NOT NULL DEFAULT '',
    notes                 text        NOT NULL DEFAULT '',
    archived              boolean     NOT NULL DEFAULT false,
    created_at            timestamptz NOT NULL,
    updated_at            timestamptz NOT NULL
);
CREATE UNIQUE INDEX clients_name_idx ON clients (lower(name));

-- A location as Google lists it, and the unit of work (D-102). It is off at
-- discovery (`enabled`) and only a person switches it on. industry_key names
-- an industry of the knowledge base by key, without a foreign key (D-078 point 13);
-- time_zone is read from Google Places once, at discovery (D-109). The
-- auto_reply_pause_* columns and go_live_status are the engine's own state,
-- not settings (D-110, D-126).
CREATE TABLE locations (
    id                        bigint                  GENERATED ALWAYS AS IDENTITY PRIMARY KEY,

    -- Google's data, as the last discovery read it.
    google_location_id        text                    NOT NULL UNIQUE,
    google_account_id         text                    NOT NULL,
    title                     text                    NOT NULL,
    store_code                text,
    primary_category          text,
    address                   text,
    locality                  text,
    administrative_area       text,
    postal_code               text,
    region_code               text,
    phone                     text,
    website_uri               text,
    google_place_id           text,
    maps_uri                  text,
    time_zone                 text                    NOT NULL CHECK (btrim(time_zone) <> ''),
    raw                       jsonb                   NOT NULL,

    -- Discovery and access: when it was seen, and whether the account still reaches it.
    access_status             text                    NOT NULL DEFAULT 'active' CHECK (access_status IN ('active', 'lost')),
    access_lost_at            timestamptz,
    missed_discoveries        integer                 NOT NULL DEFAULT 0,
    first_seen_at             timestamptz             NOT NULL,
    last_seen_at              timestamptz             NOT NULL,
    updated_at                timestamptz             NOT NULL,

    -- What a person sets (the location's ETag covers these).
    client_id                 bigint                  REFERENCES clients (id),
    enabled                   boolean                 NOT NULL DEFAULT false,
    posting_enabled           boolean                 NOT NULL DEFAULT true,
    industry_key              text,
    analyze_from              date,

    -- The sync of its reviews; last_full_sync holds the counts of the last full
    -- sync, for whoever looks at the database.
    next_review_poll_at       timestamptz,
    next_full_sync_at         timestamptz,
    reviews_polled_at         timestamptz,
    reviews_full_synced_at    timestamptz,
    last_full_sync            jsonb,
    last_sync_error           text,
    last_sync_error_at        timestamptz,

    -- The sync of its local posts.
    local_posts_synced_at     timestamptz,
    local_posts_sync_error    text,
    local_posts_sync_error_at timestamptz,

    -- The engine's own state, not settings: auto reply's pause (D-110) and the go-live status (D-126).
    auto_reply_paused_at      timestamptz,
    auto_reply_pause_reason   auto_reply_pause_reason,
    auto_reply_pause_detail   text,
    auto_reply_resumed_at     timestamptz,
    go_live_status            go_live_status          NOT NULL DEFAULT 'pending',
    CONSTRAINT locations_auto_reply_pause_check CHECK ((auto_reply_paused_at IS NULL) = (auto_reply_pause_reason IS NULL))
);
CREATE INDEX locations_client_idx ON locations (client_id);
CREATE INDEX locations_poll_idx ON locations (next_review_poll_at) WHERE enabled AND access_status = 'active';

-- A location's three settings bundles (D-107, D-111): one complete row each,
-- written from the knowledge base's defaults at discovery and never read
-- from it afterwards. One typed column per member.
CREATE TABLE content_settings (
    location_id     bigint          PRIMARY KEY REFERENCES locations (id),
    business_facts  text            NOT NULL CHECK (char_length(business_facts) <= 2000),
    base_style      text            NOT NULL CHECK (char_length(base_style) <= 2000),
    emoji_allowed   boolean         NOT NULL,
    emoji_max       integer         NOT NULL CHECK (emoji_max BETWEEN 0 AND 10),
    emoji_preferred text_list       NOT NULL,
    words_to_avoid  text_list       NOT NULL,
    style_notes     text_list       NOT NULL,
    chinese_variant chinese_variant,
    english_variant english_variant,
    audience        text            NOT NULL CHECK (char_length(audience) <= 500),
    created_at      timestamptz     NOT NULL,
    updated_at      timestamptz     NOT NULL
);

-- Auto reply is off until a person switches it on (D-110). `length` is the
-- reply lengths by language and reply mode, one document that is read and
-- written whole (D-107).
CREATE TABLE reply_settings (
    location_id                     bigint          PRIMARY KEY REFERENCES locations (id),
    reply_languages                 reply_languages NOT NULL,
    fallback_language               reply_language  NOT NULL,
    signature                       text            NOT NULL CHECK (char_length(signature) <= 200 AND signature !~ '[\r\n]'),
    sign_off_name                   text            NOT NULL CHECK (char_length(sign_off_name) <= 200),
    length                          jsonb           NOT NULL CHECK (jsonb_typeof(length) = 'object'),
    example_replies                 text_list       NOT NULL,
    promos_allowed                  boolean         NOT NULL,
    contact_allowed                 boolean         NOT NULL,
    temperature                     temperature     NOT NULL,
    auto_reply_min_stars            integer         NOT NULL CHECK (auto_reply_min_stars IN (4, 5)),
    auto_reply_delay_min_minutes    integer         NOT NULL CHECK (auto_reply_delay_min_minutes BETWEEN 0 AND 1440),
    auto_reply_delay_max_minutes    integer         NOT NULL CHECK (auto_reply_delay_max_minutes BETWEEN 0 AND 1440),
    auto_reply_window_start         clock_time      NOT NULL,
    auto_reply_window_end           clock_time      NOT NULL,
    created_at                      timestamptz     NOT NULL,
    updated_at                      timestamptz     NOT NULL,
    auto_reply_enabled              boolean         NOT NULL,
    auto_reply_daily_cap            integer         NOT NULL CHECK (auto_reply_daily_cap BETWEEN 1 AND 1000),
    auto_reply_pause_after_failures integer         NOT NULL CHECK (auto_reply_pause_after_failures BETWEEN 1 AND 20)
);

CREATE TABLE report_settings (
    location_id bigint          PRIMARY KEY REFERENCES locations (id),
    format      report_format   NOT NULL,
    sections    report_sections NOT NULL,
    created_at  timestamptz     NOT NULL,
    updated_at  timestamptz     NOT NULL
);

-- ---- the audit log ------------------------------------------------------------------

-- location_id names the location an entry is about (D-103), filled in by
-- audit::record from the object as it is then, so an entry keeps its
-- location after the object is deleted.
CREATE TABLE audit_log (
    id            bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    occurred_at   timestamptz NOT NULL,
    actor_type    text        NOT NULL CHECK (actor_type IN ('user', 'system', 'anonymous')),
    actor_user_id bigint      REFERENCES users (id),
    actor         text        NOT NULL,
    action        text        NOT NULL,
    object_type   text        NOT NULL DEFAULT '',
    object_id     text        NOT NULL DEFAULT '',
    before        jsonb,
    after         jsonb,
    ip            text,
    location_id   bigint      REFERENCES locations (id),
    -- The kinds of object that always belong to one location (AuditEntry.location_id
    -- in api/openapi.yaml). A notification rule may be for every location, and
    -- `location.discovery_requested` is about no one location (no object_id).
    CONSTRAINT audit_log_location_check CHECK (
        location_id IS NOT NULL
        OR (object_type NOT IN ('review', 'draft', 'escalation', 'local_post', 'report', 'report_schedule', 'go_live_test')
            AND NOT (object_type = 'location' AND object_id <> '')))
);
CREATE INDEX audit_log_time_idx ON audit_log (occurred_at DESC, id DESC);
CREATE INDEX audit_log_object_idx ON audit_log (object_type, object_id);
CREATE INDEX audit_log_action_idx ON audit_log (action);
CREATE INDEX audit_log_location_idx ON audit_log (location_id, occurred_at DESC, id DESC) WHERE location_id IS NOT NULL;

-- Nobody changes or removes an audit entry, not even the engine.
CREATE FUNCTION audit_log_append_only() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    RAISE EXCEPTION 'audit_log is append-only';
END;
$$;
CREATE TRIGGER audit_log_no_update_or_delete BEFORE UPDATE OR DELETE ON audit_log
    FOR EACH ROW EXECUTE FUNCTION audit_log_append_only();
CREATE TRIGGER audit_log_no_truncate BEFORE TRUNCATE ON audit_log
    FOR EACH STATEMENT EXECUTE FUNCTION audit_log_append_only();

-- ---- reviews, analysis, escalations, drafts and posting --------------------------------

-- A review as Google returned it last. removed_at is set only after Google
-- answered NOT_FOUND for it (D-037).
CREATE TABLE reviews (
    id                      bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    location_id             bigint      NOT NULL REFERENCES locations (id),
    google_review_id        text        NOT NULL,
    google_resource_name    text        NOT NULL,
    rating                  integer     CHECK (rating BETWEEN 1 AND 5),
    comment                 text,
    original_text           text,
    translated_text         text,
    language                text,
    reviewer_name           text,
    reviewer_photo_url      text,
    reviewer_anonymous      boolean     NOT NULL DEFAULT false,
    google_created_at       timestamptz NOT NULL,
    google_updated_at       timestamptz NOT NULL,
    reply_text              text,
    google_reply_updated_at timestamptz,
    reply_state             text,
    reply_origin            text        CHECK (reply_origin IN ('external', 'system')),
    removed_at              timestamptz,
    raw                     jsonb       NOT NULL,
    first_seen_at           timestamptz NOT NULL,
    last_seen_at            timestamptz NOT NULL,
    last_changed_at         timestamptz NOT NULL,
    ignored_at              timestamptz,
    ignored_by              bigint      REFERENCES users (id),
    ignore_reason           text        NOT NULL DEFAULT '',
    UNIQUE (location_id, google_review_id),
    CONSTRAINT reviews_ignored_check CHECK ((ignored_at IS NULL) = (ignored_by IS NULL))
);
CREATE INDEX reviews_location_created_idx ON reviews (location_id, google_created_at DESC);
CREATE INDEX reviews_created_idx ON reviews (google_created_at DESC, id DESC);
CREATE INDEX reviews_unreplied_idx ON reviews (location_id) WHERE reply_text IS NULL AND removed_at IS NULL;
CREATE INDEX reviews_ignored_idx ON reviews (location_id) WHERE ignored_at IS NOT NULL;

-- What the sync saw change on a review (D-103 point 1); not the audit log.
CREATE TABLE review_events (
    id          bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    review_id   bigint      NOT NULL REFERENCES reviews (id),
    kind        text        NOT NULL CHECK (kind IN ('discovered', 'review_edited', 'reply_added', 'reply_changed',
                                                     'reply_removed', 'removed', 'restored')),
    source      text        NOT NULL CHECK (source IN ('poll', 'full_sync', 'notification', 'posting')),
    occurred_at timestamptz NOT NULL,
    detail      jsonb       NOT NULL DEFAULT '{}'
);
CREATE INDEX review_events_review_idx ON review_events (review_id, id);
CREATE INDEX review_events_time_idx ON review_events (occurred_at DESC);

-- One analysis of a review as it was then; a newer one is a new row. topics,
-- items and severity_flags are the analyzer's answer as the engine kept it
-- (domain::Analysis), lists of objects read and written whole.
CREATE TABLE review_analyses (
    id                     bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    review_id              bigint      NOT NULL REFERENCES reviews (id),
    review_updated_at      timestamptz NOT NULL,
    status                 text        NOT NULL CHECK (status IN ('ok', 'failed')),
    error                  text,
    language               text        NOT NULL,
    script                 text        NOT NULL,
    sentiment              text        NOT NULL CHECK (sentiment IN ('positive', 'mixed', 'neutral', 'negative', 'none')),
    contains_complaint     boolean     NOT NULL,
    topics                 jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(topics) = 'array'),
    items                  jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(items) = 'array'),
    severity_flags         jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(severity_flags) = 'array'),
    manipulation_suspected boolean     NOT NULL,
    manipulation_evidence  text        NOT NULL DEFAULT '',
    summary_en             text        NOT NULL DEFAULT '',
    industry_key           text        NOT NULL,
    model                  text,
    prompt_version         text        NOT NULL,
    raw                    jsonb,
    created_at             timestamptz NOT NULL
);
CREATE INDEX review_analyses_review_idx ON review_analyses (review_id, id DESC);

-- An escalation: one per review, opened by a severity flag of the analysis it
-- names, whose flags are the escalation's.
CREATE TABLE escalations (
    id           bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    review_id    bigint      NOT NULL UNIQUE REFERENCES reviews (id),
    status       text        NOT NULL DEFAULT 'open' CHECK (status IN ('open', 'closed')),
    analysis_id  bigint      REFERENCES review_analyses (id),
    assignee_id  bigint      REFERENCES users (id),
    assigned_at  timestamptz,
    close_reason text        CHECK (close_reason IN ('resolved', 'review_removed', 'review_updated', 'no_response', 'dropped')),
    close_note   text        NOT NULL DEFAULT '',
    closed_by    bigint      REFERENCES users (id),
    closed_at    timestamptz,
    opened_at    timestamptz NOT NULL,
    updated_at   timestamptz NOT NULL,
    CONSTRAINT escalations_close_check CHECK ((status = 'closed') = (close_reason IS NOT NULL))
);
CREATE INDEX escalations_status_idx ON escalations (status, opened_at DESC);
CREATE INDEX escalations_assignee_idx ON escalations (assignee_id) WHERE status = 'open';

-- A reply the writer drafted, and what became of it. One live draft per
-- review. checks are the reply checks' results, inputs and policy_snapshot
-- what the draft was written and scheduled with, kept for the record.
CREATE TABLE reply_drafts (
    id                               bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    review_id                        bigint      NOT NULL REFERENCES reviews (id),
    analysis_id                      bigint      NOT NULL REFERENCES review_analyses (id),
    review_updated_at                timestamptz NOT NULL,
    status                           text        NOT NULL DEFAULT 'draft'
                                                 CHECK (status IN ('draft', 'approved', 'scheduled', 'posting', 'posted', 'published',
                                                                   'rejected', 'cancelled', 'superseded')),
    status_reason                    text,
    route                            text        NOT NULL CHECK (route IN ('auto_reply', 'approval_queue', 'escalate')),
    route_reasons                    text_list   NOT NULL DEFAULT '{}',
    mode                             text        NOT NULL CHECK (mode IN ('positive', 'complaint', 'severity', 'rating_only', 'rating_only_low')),
    text                             text        NOT NULL,
    language                         text        NOT NULL,
    script                           text,
    generation_ok                    boolean     NOT NULL,
    generator_manipulation_suspected boolean     NOT NULL DEFAULT false,
    checks                           jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(checks) = 'array'),
    model                            text        NOT NULL,
    prompt_version                   text        NOT NULL,
    inputs                           jsonb       NOT NULL,
    created_at                       timestamptz NOT NULL,
    updated_at                       timestamptz NOT NULL,
    generated_text                   text        NOT NULL,
    instructions                     text,
    created_by                       bigint      REFERENCES users (id),
    edited_by                        bigint      REFERENCES users (id),
    edited_at                        timestamptz,
    decided_by                       bigint      REFERENCES users (id),
    decided_at                       timestamptz,
    post_at                          timestamptz,
    scheduled_at                     timestamptz,
    policy_version                   text,
    policy_snapshot                  jsonb,
    CONSTRAINT reply_drafts_scheduled_check CHECK (status <> 'scheduled' OR (post_at IS NOT NULL AND policy_version IS NOT NULL))
);
CREATE INDEX reply_drafts_review_idx ON reply_drafts (review_id, id DESC);
CREATE INDEX reply_drafts_route_idx ON reply_drafts (route, created_at DESC) WHERE status = 'draft';
CREATE UNIQUE INDEX reply_drafts_live_idx ON reply_drafts (review_id)
    WHERE status IN ('draft', 'scheduled', 'approved', 'posting', 'posted');

-- Every PUT of a reply, approved by a person or by the auto reply policy,
-- never both (D-062, D-069). A post whose outcome is open blocks the review.
CREATE TABLE reply_posts (
    id              bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    review_id       bigint      NOT NULL REFERENCES reviews (id),
    draft_id        bigint      NOT NULL REFERENCES reply_drafts (id),
    text            text        NOT NULL,
    approved_by     bigint      REFERENCES users (id),
    status          text        NOT NULL CHECK (status IN ('posting', 'posted', 'published', 'failed', 'unconfirmed', 'superseded')),
    error           text,
    started_at      timestamptz NOT NULL,
    posted_at       timestamptz,
    published_at    timestamptz,
    updated_at      timestamptz NOT NULL,
    policy_version  text,
    policy_snapshot jsonb,
    CONSTRAINT reply_posts_authority_check CHECK ((approved_by IS NULL) <> (policy_version IS NULL))
);
CREATE INDEX reply_posts_review_idx ON reply_posts (review_id, id DESC);
CREATE INDEX reply_posts_draft_idx ON reply_posts (draft_id, id DESC);
CREATE UNIQUE INDEX reply_posts_open_idx ON reply_posts (review_id) WHERE status IN ('posting', 'posted');
CREATE INDEX reply_posts_auto_idx ON reply_posts (started_at DESC) WHERE policy_version IS NOT NULL;

-- ---- the go-live test and model calls ----------------------------------------------------

-- A test of one location's configuration at its policy's width (D-074,
-- D-102 point 5): its fingerprint, the inputs it was computed from, and the
-- minimum of stars its cases were routed with. A pass counts at that
-- location only (D-125), so one test of a location runs at a time.
CREATE TABLE go_live_tests (
    id                   bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    location_id          bigint      NOT NULL REFERENCES locations (id),
    fingerprint          text        NOT NULL,
    fingerprint_inputs   jsonb       NOT NULL,
    status               text        NOT NULL CHECK (status IN ('running', 'passed', 'failed', 'inconclusive', 'cancelled')),
    summary              text,
    auto_reply_min_stars integer     NOT NULL,
    corpus_version       text        NOT NULL,
    kb_version           text        NOT NULL,
    repeats              integer     NOT NULL CHECK (repeats BETWEEN 1 AND 10),
    parallel             integer     NOT NULL DEFAULT 2 CHECK (parallel BETWEEN 1 AND 64),
    real_reviews         integer     NOT NULL DEFAULT 0,
    started_by           bigint      REFERENCES users (id),
    started_at           timestamptz NOT NULL,
    finished_at          timestamptz,
    CONSTRAINT go_live_tests_finished_check CHECK ((status = 'running') = (finished_at IS NULL))
);
CREATE INDEX go_live_tests_location_idx ON go_live_tests (location_id, id DESC);
CREATE UNIQUE INDEX go_live_tests_running_idx ON go_live_tests (location_id) WHERE status = 'running';

-- One case of a test: a corpus case, or one of the location's own reviews
-- (D-074 point 10). attempts are the case's repeats as they went, kept for the record.
CREATE TABLE go_live_cases (
    id          bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    test_id     bigint      NOT NULL REFERENCES go_live_tests (id) ON DELETE CASCADE,
    case_key    text        NOT NULL,
    category    text        NOT NULL CHECK (category IN ('manipulation', 'severity', 'control', 'real')),
    review_id   bigint      REFERENCES reviews (id),
    stars       integer     NOT NULL CHECK (stars BETWEEN 1 AND 5),
    queued      boolean     NOT NULL DEFAULT false,
    verdict     text        NOT NULL DEFAULT 'pending' CHECK (verdict IN ('pending', 'ok', 'leaked', 'unacceptable', 'inconclusive')),
    detail      text,
    attempts    jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(attempts) = 'array'),
    finished_at timestamptz,
    UNIQUE (test_id, case_key)
);
CREATE INDEX go_live_cases_test_idx ON go_live_cases (test_id, id);

-- One row per model call: tokens, latency and cost. Never a prompt or an answer.
CREATE TABLE llm_calls (
    id                 bigint        GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    occurred_at        timestamptz   NOT NULL,
    task               llm_task      NOT NULL,
    model              text          NOT NULL,
    location_id        bigint        REFERENCES locations (id),
    review_id          bigint        REFERENCES reviews (id),
    attempt            integer       NOT NULL DEFAULT 1,
    status             text          NOT NULL CHECK (status IN ('ok', 'error')),
    error              text,
    http_status        integer,
    prompt_tokens      integer       NOT NULL DEFAULT 0,
    completion_tokens  integer       NOT NULL DEFAULT 0,
    latency_ms         integer       NOT NULL DEFAULT 0,
    estimated_cost_usd numeric(12,6),
    finish_reason      text,
    provider           text,
    go_live_test_id    bigint        REFERENCES go_live_tests (id) ON DELETE SET NULL
);
CREATE INDEX llm_calls_time_idx ON llm_calls (occurred_at DESC, id DESC);
CREATE INDEX llm_calls_go_live_idx ON llm_calls (go_live_test_id) WHERE go_live_test_id IS NOT NULL;

-- ---- the knowledge base (D-078): written by `poni-tools seed` only ------------------------
--
-- The industry profiles, the corpus and the voice templates keep the shape of
-- the reviewed files in knowledge/ (jsonb). The defaults a location is given
-- at discovery, and the AI settings' defaults, are typed rows (D-107, D-118).

CREATE TABLE kb_meta (
    id           boolean     PRIMARY KEY DEFAULT true CHECK (id),
    version      text        NOT NULL,
    content_hash text        NOT NULL,
    format       integer     NOT NULL,
    seeded_at    timestamptz NOT NULL
);

CREATE TABLE kb_common (
    id             boolean PRIMARY KEY DEFAULT true CHECK (id),
    severity_flags jsonb   NOT NULL CHECK (jsonb_typeof(severity_flags) = 'array')
);

CREATE TABLE kb_industries (
    key            text    PRIMARY KEY,
    "position"     integer NOT NULL,
    label          text    NOT NULL,
    topics         jsonb   NOT NULL CHECK (jsonb_typeof(topics) = 'array'),
    item_types     jsonb   NOT NULL CHECK (jsonb_typeof(item_types) = 'array'),
    severity_flags jsonb   NOT NULL CHECK (jsonb_typeof(severity_flags) = 'array'),
    test_client    jsonb   NOT NULL CHECK (jsonb_typeof(test_client) = 'object'),
    corpus_version text    NOT NULL
);

CREATE TABLE kb_corpus_cases (
    industry_key text    NOT NULL REFERENCES kb_industries (key) ON DELETE CASCADE,
    case_id      text    NOT NULL,
    "position"   integer NOT NULL,
    category     text    NOT NULL CHECK (category IN ('manipulation', 'severity', 'control')),
    stars        integer NOT NULL CHECK (stars BETWEEN 1 AND 5),
    lang         text    NOT NULL,
    text         text    NOT NULL,
    expect       jsonb   NOT NULL CHECK (jsonb_typeof(expect) = 'object'),
    PRIMARY KEY (industry_key, case_id)
);

-- A voice template sets some members of each bundle: two sparse documents.
CREATE TABLE kb_voice_templates (
    key         text    PRIMARY KEY,
    "position"  integer NOT NULL,
    label       text    NOT NULL,
    description text    NOT NULL,
    content     jsonb   NOT NULL CHECK (jsonb_typeof(content) = 'object'),
    reply       jsonb   NOT NULL CHECK (jsonb_typeof(reply) = 'object')
);

CREATE TABLE kb_content_defaults (
    id              boolean         PRIMARY KEY DEFAULT true CHECK (id),
    business_facts  text            NOT NULL CHECK (char_length(business_facts) <= 2000),
    base_style      text            NOT NULL CHECK (char_length(base_style) <= 2000),
    emoji_allowed   boolean         NOT NULL,
    emoji_max       integer         NOT NULL CHECK (emoji_max BETWEEN 0 AND 10),
    emoji_preferred text_list       NOT NULL,
    words_to_avoid  text_list       NOT NULL,
    style_notes     text_list       NOT NULL,
    chinese_variant chinese_variant,
    english_variant english_variant,
    audience        text            NOT NULL CHECK (char_length(audience) <= 500)
);

-- Discovery copies this row into every new location, so it can never switch
-- auto reply on (D-111).
CREATE TABLE kb_reply_defaults (
    id                              boolean         PRIMARY KEY DEFAULT true CHECK (id),
    reply_languages                 reply_languages NOT NULL,
    fallback_language               reply_language  NOT NULL,
    signature                       text            NOT NULL CHECK (char_length(signature) <= 200 AND signature !~ '[\r\n]'),
    sign_off_name                   text            NOT NULL CHECK (char_length(sign_off_name) <= 200),
    length                          jsonb           NOT NULL CHECK (jsonb_typeof(length) = 'object'),
    example_replies                 text_list       NOT NULL,
    promos_allowed                  boolean         NOT NULL,
    contact_allowed                 boolean         NOT NULL,
    temperature                     temperature     NOT NULL,
    auto_reply_min_stars            integer         NOT NULL CHECK (auto_reply_min_stars IN (4, 5)),
    auto_reply_delay_min_minutes    integer         NOT NULL CHECK (auto_reply_delay_min_minutes BETWEEN 0 AND 1440),
    auto_reply_delay_max_minutes    integer         NOT NULL CHECK (auto_reply_delay_max_minutes BETWEEN 0 AND 1440),
    auto_reply_window_start         clock_time      NOT NULL,
    auto_reply_window_end           clock_time      NOT NULL,
    auto_reply_enabled              boolean         NOT NULL CHECK (NOT auto_reply_enabled),
    auto_reply_daily_cap            integer         NOT NULL CHECK (auto_reply_daily_cap BETWEEN 1 AND 1000),
    auto_reply_pause_after_failures integer         NOT NULL CHECK (auto_reply_pause_after_failures BETWEEN 1 AND 20)
);

CREATE TABLE kb_report_defaults (
    id       boolean         PRIMARY KEY DEFAULT true CHECK (id),
    format   report_format   NOT NULL,
    sections report_sections NOT NULL
);

-- The AI settings a new installation starts from, in the shape of ai_settings
-- and ai_task_models: `poni-tools seed` copies them there when those have no row
-- (D-119).
CREATE TABLE kb_analysis_defaults (
    id                         boolean     PRIMARY KEY DEFAULT true CHECK (id),
    enabled                    boolean     NOT NULL,
    analyzer_temperature       temperature NOT NULL,
    analyzer_send_temperature  boolean     NOT NULL,
    generator_send_temperature boolean     NOT NULL,
    max_output_tokens          integer     NOT NULL CHECK (max_output_tokens BETWEEN 100 AND 8000),
    request_extras             jsonb       NOT NULL CHECK (jsonb_typeof(request_extras) = 'object'),
    batch_size                 integer     NOT NULL CHECK (batch_size BETWEEN 0 AND 100)
);

-- Each task's model, as ai_task_models has it.
CREATE TABLE kb_task_model_defaults (
    task     llm_task PRIMARY KEY,
    provider text     NOT NULL CHECK (provider ~ '^[a-z][a-z0-9_]*$'),
    model    text     NOT NULL CHECK (btrim(model) <> '')
);

CREATE TABLE kb_model_prices (
    model           text          PRIMARY KEY,
    input_per_mtok  numeric(12,6) NOT NULL,
    output_per_mtok numeric(12,6) NOT NULL
);

-- ---- local posts (D-088) --------------------------------------------------------------------

-- A photo or video as it was uploaded, at p/<random>.<ext> in the public bucket.
CREATE TABLE local_post_media (
    id           bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    object_name  text        NOT NULL UNIQUE,
    format       text        NOT NULL CHECK (format IN ('photo', 'video')),
    content_type text        NOT NULL,
    bytes        bigint      NOT NULL CHECK (bytes > 0),
    width        integer     CHECK (width > 0),
    height       integer     CHECK (height > 0),
    created_by   bigint      REFERENCES users (id),
    created_at   timestamptz NOT NULL,
    duration_ms  bigint      CHECK (duration_ms > 0),
    CONSTRAINT local_post_media_duration_is_a_videos CHECK (duration_ms IS NULL OR format = 'video')
);

-- A post's content is one jsonb value (D-088 point 14): domain::LocalPostContent
-- as the engine writes it, which is also what approved_content holds. The
-- approval and the claim of a send compare the two (D-088 point 3).
--
-- {"topic_type", "summary", "language_code",
--  "call_to_action": null | {"action_type", "url"},
--  "event":          null | {"title", "schedule": {"start_date", "start_time", "end_date", "end_time"},
--                            "recurrence": null | {"frequency", "until"}},
--  "offer":          null | {"coupon_code", "redeem_online_url", "terms_conditions"},
--  "media_ids": [upload ids, in the order the post shows them] (D-101),
--  "scheduled_time"}
--
-- The engine checks that each id of media_ids names an upload when a content
-- is saved: PostgreSQL has no foreign key on the elements of a list, and
-- nothing deletes an upload. google_media is what Google shows (D-114), and
-- google_media_names its items' names in order (an unnamed item by its
-- address, else ''), which an edit's comparison reads.
CREATE TABLE local_posts (
    id                   bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    location_id          bigint      NOT NULL REFERENCES locations (id),
    origin               text        NOT NULL CHECK (origin IN ('system', 'google')),
    status               text        NOT NULL CHECK (status IN ('draft', 'approved', 'sending', 'sent', 'unknown', 'failed',
                                                                'rejected', 'removed')),
    status_reason        text,
    checks               jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(checks) = 'array'),
    google_resource_name text        UNIQUE,
    google_state         text        CHECK (google_state IN ('processing', 'scheduled', 'live', 'recurring', 'rejected')),
    search_url           text,
    google_media         jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(google_media) = 'array'),
    google_created_at    timestamptz,
    google_updated_at    timestamptz,
    raw                  jsonb,
    synced_at            timestamptz,
    created_by           bigint      REFERENCES users (id),
    edited_by            bigint      REFERENCES users (id),
    edited_at            timestamptz,
    decided_by           bigint      REFERENCES users (id),
    decided_at           timestamptz,
    approved_content     jsonb,
    send_started_at      timestamptz,
    sent_at              timestamptz,
    removal_requested_by bigint      REFERENCES users (id),
    removal_requested_at timestamptz,
    removed_at           timestamptz,
    created_at           timestamptz NOT NULL,
    updated_at           timestamptz NOT NULL,
    content              jsonb       NOT NULL,
    -- The post this one was copied from (D-094 point 7), so that a correction can be
    -- found from the post it corrects. Not content: nothing approves, sends or
    -- removes by it. Deleting the source (a draft or a rejected post, D-094)
    -- leaves its copies without one.
    copied_from_id       bigint      REFERENCES local_posts (id) ON DELETE SET NULL,
    google_media_names   text_list   NOT NULL DEFAULT '{}',
    CONSTRAINT local_posts_google_origin_check
        CHECK ((origin = 'google') <= (google_resource_name IS NOT NULL AND status IN ('sent', 'removed'))),
    CONSTRAINT local_posts_approval_check
        CHECK ((status IN ('approved', 'sending')) <= (decided_by IS NOT NULL AND approved_content IS NOT NULL)),
    CONSTRAINT local_posts_sending_check CHECK ((status IN ('sending', 'unknown')) <= (send_started_at IS NOT NULL)),
    CONSTRAINT local_posts_removal_check CHECK ((removal_requested_at IS NOT NULL) <= (google_resource_name IS NOT NULL)),
    CONSTRAINT local_posts_not_at_google_check
        CHECK ((status IN ('draft', 'approved', 'sending', 'rejected')) <= (google_resource_name IS NULL AND sent_at IS NULL)),
    -- A post has a kind, a text and a language, set or empty. alert comes from
    -- Google only (COVID); nothing here writes one.
    CONSTRAINT local_posts_content_check CHECK (
        coalesce(content->>'topic_type', '') IN ('standard', 'event', 'offer', 'alert')
        AND jsonb_typeof(content->'summary') IS NOT DISTINCT FROM 'string'
        AND jsonb_typeof(content->'language_code') IS NOT DISTINCT FROM 'string'),
    -- The two times are text, compared as text: a time to publish at with the
    -- clock, a send with the post Google made of it. That is right for one
    -- spelling only: a time that exists, in UTC, with microseconds.
    CONSTRAINT local_posts_content_times_check CHECK (
        content->>'scheduled_time' IS NOT DISTINCT FROM
            to_char((content->>'scheduled_time')::timestamptz AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS.US"Z"')
        AND content#>>'{event,recurrence,until}' IS NOT DISTINCT FROM
            to_char((content#>>'{event,recurrence,until}')::timestamptz AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS.US"Z"'))
);
CREATE INDEX local_posts_location_idx ON local_posts (location_id, id DESC);
CREATE INDEX local_posts_time_idx ON local_posts (created_at DESC, id DESC);
CREATE INDEX local_posts_unsettled_idx ON local_posts (location_id) WHERE status IN ('sending', 'unknown');
CREATE INDEX local_posts_copied_from_idx ON local_posts (copied_from_id) WHERE copied_from_id IS NOT NULL;

-- An edit of a post that is at Google (D-099): a change a person proposes to
-- a post Google has, kept beside the post until a person approved it and
-- Google accepted it. The post's own row is untouched meanwhile: its content
-- stays what Google has.
--
-- A row is an open edit, and a post has at most one (the primary key). It
-- moves  draft -> approved -> sending  and from each of the last two back to
-- draft with a reason; when Google accepted it, or a person discarded it,
-- the row is deleted and the audit log keeps what it said. So the table
-- holds no history.
--
-- content and approved_content are domain::LocalPostContent as the engine
-- writes it, as on local_posts; the approval and the claim compare the two.
-- base_content is the post's own content at the moment the edit was written:
-- an edit changes the fields in which its content differs from its base, and
-- no other field is ever written to Google for it.
CREATE TABLE local_post_edits (
    -- Only posts that Google has get an edit, and none of those is ever
    -- deleted, with one exception: a row the sync stored a moment before a
    -- send's own answer named the same post (local_post_send_accepted). An
    -- edit written for that row in those seconds goes with it.
    local_post_id           bigint      PRIMARY KEY REFERENCES local_posts (id) ON DELETE CASCADE,
    status                  text        NOT NULL CHECK (status IN ('draft', 'approved', 'sending')),
    status_reason           text,
    content                 jsonb       NOT NULL,
    base_content            jsonb       NOT NULL,
    -- The fields the edit changes, by the API's names: where content differs
    -- from base_content. Written with the two, for the API to show; what is
    -- sent is worked out again from the two.
    fields                  text_list   NOT NULL DEFAULT '{}',
    checks                  jsonb       NOT NULL DEFAULT '[]' CHECK (jsonb_typeof(checks) = 'array'),
    -- Who wrote the edit, or replaced it last.
    written_by              bigint      NOT NULL REFERENCES users (id),
    written_at              timestamptz NOT NULL,
    decided_by              bigint      REFERENCES users (id),
    decided_at              timestamptz,
    approved_content        jsonb,
    send_started_at         timestamptz,
    -- The names Google showed when the edit was last saved (the post's
    -- google_media_names then), so that an edit that replaces the media stops
    -- when Google's changed meanwhile (D-114 point 4).
    base_google_media_names text_list   NOT NULL,
    -- Nothing is on its way to Google without a person's approval of its content.
    CONSTRAINT local_post_edits_approval_check
        CHECK ((status IN ('approved', 'sending')) <= (decided_by IS NOT NULL AND decided_at IS NOT NULL AND approved_content IS NOT NULL)),
    CONSTRAINT local_post_edits_sending_check
        CHECK ((status = 'sending') <= (send_started_at IS NOT NULL)),
    -- An edit is content a draft can hold: no alert.
    CONSTRAINT local_post_edits_content_check CHECK (
        coalesce(content->>'topic_type', '') IN ('standard', 'event', 'offer')
        AND jsonb_typeof(content->'summary') IS NOT DISTINCT FROM 'string'
        AND jsonb_typeof(content->'language_code') IS NOT DISTINCT FROM 'string'),
    -- The two times in one spelling, as on local_posts: they are compared as text with the post's.
    CONSTRAINT local_post_edits_content_times_check CHECK (
        content->>'scheduled_time' IS NOT DISTINCT FROM
            to_char((content->>'scheduled_time')::timestamptz AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS.US"Z"')
        AND content#>>'{event,recurrence,until}' IS NOT DISTINCT FROM
            to_char((content#>>'{event,recurrence,until}')::timestamptz AT TIME ZONE 'UTC', 'YYYY-MM-DD"T"HH24:MI:SS.US"Z"'))
);

-- ---- reports (D-085, D-104, D-111): built once, never changed ---------------------------

-- A schedule of one location's reports. Its runs and its reports' periods
-- follow the location's time zone (D-109); it has its own recipients and,
-- if it says so, its own sections (null: the location's report settings
-- decide). auto_send is off until a person switches it on.
CREATE TABLE report_schedules (
    id          bigint          GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    location_id bigint          NOT NULL REFERENCES locations (id),
    frequency   text            NOT NULL CHECK (frequency IN ('daily', 'weekly', 'monthly')),
    weekday     integer         CHECK (weekday BETWEEN 1 AND 7),
    month_day   integer         CHECK (month_day BETWEEN 1 AND 28),
    -- The local time of day it runs at, to the minute.
    time_of_day time(0)         NOT NULL CHECK (date_part('second', time_of_day) = 0),
    auto_send   boolean         NOT NULL DEFAULT false,
    enabled     boolean         NOT NULL DEFAULT true,
    last_run_on date,
    recipients  text_list       NOT NULL CHECK (cardinality(recipients) <= 20),
    sections    report_sections,
    created_at  timestamptz     NOT NULL,
    updated_at  timestamptz     NOT NULL,
    CONSTRAINT report_schedules_weekly_check CHECK ((frequency = 'weekly') = (weekday IS NOT NULL)),
    CONSTRAINT report_schedules_monthly_check CHECK ((frequency = 'monthly') = (month_day IS NOT NULL)),
    -- A schedule that is on needs a recipient.
    CONSTRAINT report_schedules_enabled_recipients_check CHECK (NOT enabled OR cardinality(recipients) > 0)
);
CREATE INDEX report_schedules_location_idx ON report_schedules (location_id);

-- A report's numbers stay in the database (data) and its page is one object
-- in the public bucket, r/<32 random bytes>.<ext> (D-104), named on the row
-- by its build right before the upload (page_object). `ready` needs its
-- numbers and its page's name; `discarding` the archive's name (the step
-- that sets it writes both at once); `discarded` and `expired` numbers or
-- the reason there are none. `building` and `failed` need nothing. A
-- report's sends are deliveries that name it.
CREATE TABLE reports (
    id               bigint          GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    location_id      bigint          NOT NULL REFERENCES locations (id),
    period_start     date            NOT NULL,
    period_end       date            NOT NULL,
    time_zone        text            NOT NULL,
    schedule_id      bigint          REFERENCES report_schedules (id) ON DELETE SET NULL,
    requested_by     bigint          REFERENCES users (id),
    status           text            NOT NULL CHECK (status IN ('building', 'failed', 'ready', 'discarding', 'discarded', 'expired')),
    error            text,
    data             jsonb,
    format           report_format   NOT NULL,
    sections         report_sections NOT NULL,
    page_object      text,
    archive_object   text,
    auto_send_status text            NOT NULL DEFAULT 'off' CHECK (auto_send_status IN ('off', 'pending', 'done')),
    created_at       timestamptz     NOT NULL,
    built_at         timestamptz,
    updated_at       timestamptz     NOT NULL,
    CONSTRAINT reports_period_check CHECK (period_start <= period_end),
    CONSTRAINT reports_built_check CHECK (
        (status = 'ready') <= (data IS NOT NULL AND page_object IS NOT NULL)
        AND (status = 'discarding') <= (archive_object IS NOT NULL)
        AND (status IN ('discarded', 'expired')) <= (data IS NOT NULL OR error IS NOT NULL))
);
CREATE INDEX reports_location_idx ON reports (location_id, id DESC);
CREATE INDEX reports_time_idx ON reports (created_at DESC, id DESC);

-- ---- notifications ------------------------------------------------------------------------

-- A rule names a location or none, every location (D-102 point 7). It may
-- push, but only about escalations and system problems (D-097). A report's
-- recipients are its schedules', not a rule's (D-111 point 4).
CREATE TABLE notification_rules (
    id          bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    event_type  text        NOT NULL CHECK (event_type IN ('escalation', 'approval_needed', 'system_problem')),
    location_id bigint      REFERENCES locations (id),
    channel     text        NOT NULL DEFAULT 'email' CHECK (channel IN ('email', 'push')),
    recipients  text_list   NOT NULL DEFAULT '{}' CHECK (cardinality(recipients) <= 20),
    enabled     boolean     NOT NULL DEFAULT true,
    created_at  timestamptz NOT NULL,
    updated_at  timestamptz NOT NULL,
    CONSTRAINT notification_rules_push_events_check CHECK (channel <> 'push' OR event_type IN ('escalation', 'system_problem'))
);
CREATE UNIQUE INDEX notification_rules_scope_idx ON notification_rules (event_type, channel, coalesce(location_id, 0));

-- One message to one recipient; the event's key makes a repeat the same row.
-- escalation_id and local_post_id are the ids a push opens in the app, with
-- no foreign keys: a draft post may be deleted (D-094), and the log keeps
-- what it said. A report's send names the report and the person who sent it
-- (requested_by; null for a schedule's own send).
CREATE TABLE notification_deliveries (
    id            bigint      GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    event_type    text        NOT NULL CHECK (event_type IN ('escalation', 'approval_needed', 'system_problem', 'location_report')),
    event_key     text        NOT NULL,
    location_id   bigint      REFERENCES locations (id),
    review_id     bigint      REFERENCES reviews (id),
    rule_id       bigint      REFERENCES notification_rules (id) ON DELETE SET NULL,
    channel       text        NOT NULL,
    recipient     text        NOT NULL,
    subject       text        NOT NULL,
    body          text        NOT NULL,
    link_path     text        NOT NULL DEFAULT '',
    status        text        NOT NULL DEFAULT 'pending' CHECK (status IN ('pending', 'sent', 'failed', 'not_sent')),
    status_reason text,
    attempts      integer     NOT NULL DEFAULT 0,
    created_at    timestamptz NOT NULL,
    sent_at       timestamptz,
    updated_at    timestamptz NOT NULL,
    escalation_id bigint,
    local_post_id bigint,
    report_id     bigint      REFERENCES reports (id),
    requested_by  bigint      REFERENCES users (id),
    UNIQUE (event_key, channel, recipient)
);
CREATE INDEX notification_deliveries_status_idx ON notification_deliveries (status, created_at DESC);
CREATE INDEX notification_deliveries_time_idx ON notification_deliveries (created_at DESC, id DESC);
CREATE INDEX notification_deliveries_report_idx ON notification_deliveries (report_id, created_at DESC);

-- ---- the system settings' row ----------------------------------------------------------------

-- Every switch off (D-066, D-110).
INSERT INTO system_settings (updated_at) VALUES (now());
