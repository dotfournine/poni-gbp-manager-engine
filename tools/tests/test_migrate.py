"""Migrations against a real PostgreSQL: each test gets its own empty schema, as the engine's tests do."""

from __future__ import annotations

import hashlib

import psycopg
import pytest

from poni_tools import cli, migrate
from poni_tools.settings import REPOSITORY

SHIPPED = REPOSITORY / "engine/migrations"


def migration(version: int, name: str, sql: str) -> migrate.Migration:
    return migrate.Migration(version, name, sql, hashlib.sha256(sql.encode()).hexdigest())


def one(conn, sql: str):
    return conn.execute(sql).fetchone()[0]


def test_shipped_migrations_apply_once_and_are_recorded(db):
    shipped = migrate.load_migrations(SHIPPED)
    before = migrate.migration_status(db, shipped)
    assert before.applied == [] and len(before.pending) == len(shipped)

    assert len(migrate.apply_migrations(db, shipped)) == len(shipped)
    assert migrate.apply_migrations(db, shipped) == [], "a second run must change nothing"

    after = migrate.migration_status(db, shipped)
    assert len(after.applied) == len(shipped) and after.pending == []
    assert one(db, "SELECT count(*) FROM schema_migrations") == len(shipped)
    assert one(db, "SELECT count(*) FROM jobs") == 0


def test_the_checksum_is_the_one_the_engine_checks(db):
    # The engine compares the same value at start: SHA-256 of the file's bytes.
    shipped = migrate.load_migrations(SHIPPED)
    first = (SHIPPED / "0001_baseline.sql").read_bytes()
    assert shipped[0].checksum == hashlib.sha256(first).hexdigest()
    assert shipped[0].name == "baseline"


def test_status_does_not_change_the_database(db):
    migrate.migration_status(db, migrate.load_migrations(SHIPPED))
    assert one(db, "SELECT to_regclass('schema_migrations')") is None


def test_applies_only_what_is_pending(db):
    files = [migration(1, "a", "CREATE TABLE a (id int)")]
    assert migrate.apply_migrations(db, files) == [1]
    files.append(migration(2, "b", "CREATE TABLE b (id int); CREATE INDEX b_id ON b (id)"))
    assert migrate.apply_migrations(db, files) == [2]


def test_a_failed_migration_rolls_back_and_keeps_earlier_ones(db):
    files = [
        migration(1, "good", "CREATE TABLE good (id int)"),
        migration(2, "bad", "CREATE TABLE half_done (id int); SELECT * FROM no_such_table"),
    ]
    with pytest.raises(migrate.MigrationError, match="0002_bad failed"):
        migrate.apply_migrations(db, files)
    status = migrate.migration_status(db, files)
    assert status.applied == [1] and status.pending == [2]
    assert one(db, "SELECT to_regclass('half_done')") is None


def test_an_edited_migration_is_rejected(db):
    migrate.apply_migrations(db, [migration(1, "a", "CREATE TABLE a (id int)")])
    with pytest.raises(migrate.MigrationError, match="changed after it was applied"):
        migrate.apply_migrations(db, [migration(1, "a", "CREATE TABLE a (id bigint)")])


def test_a_database_newer_than_the_files_is_rejected(db):
    migrate.apply_migrations(db, [migration(1, "a", "CREATE TABLE a (id int)"), migration(2, "b", "SELECT 1")])
    with pytest.raises(migrate.MigrationError, match="has migration 2"):
        migrate.migration_status(db, [migration(1, "a", "CREATE TABLE a (id int)")])


def test_a_percent_sign_in_a_migration_is_not_a_placeholder(db):
    migrate.apply_migrations(db, [migration(1, "a", "CREATE TABLE a (t text); INSERT INTO a VALUES ('100%s')")])
    assert one(db, "SELECT t FROM a") == "100%s"


def test_a_development_database_of_an_older_baseline_is_told_to_be_made_again(db):
    # D-117: until the first deploy the baseline is edited in place; a database migrated with an older one is made again.
    migrate.apply_migrations(db, [migration(1, "baseline", "CREATE TABLE a (id int)")])
    with pytest.raises(migrate.MigrationError, match="make this database again"):
        migrate.migration_status(db, migrate.load_migrations(SHIPPED))


# ---- what the schema holds (D-107, D-109, D-111, D-118) --------------------------------------


@pytest.fixture
def schema(db):
    """The shipped schema, and one location in it."""
    migrate.apply_migrations(db, migrate.load_migrations(SHIPPED))
    location = one(
        db,
        "INSERT INTO locations (google_location_id, google_account_id, title, time_zone, raw, first_seen_at, last_seen_at, "
        "updated_at) VALUES ('9001', '111', 'A Spa', 'America/New_York', '{}', now(), now(), now()) RETURNING id",
    )
    return location


def test_a_list_keeps_its_order_and_refuses_a_null_entry(db, schema):
    columns = (
        "location_id, business_facts, base_style, emoji_allowed, emoji_max, emoji_preferred, words_to_avoid, "
        "style_notes, chinese_variant, english_variant, audience, created_at, updated_at"
    )
    insert = f"INSERT INTO content_settings ({columns}) VALUES (%s, '', '', false, 0, '{{}}', %s, '{{}}', NULL, NULL, '', now(), now())"
    db.execute(insert, (schema, ["b", "a", "c"]))
    assert one(db, "SELECT words_to_avoid FROM content_settings") == ["b", "a", "c"]
    db.execute("DELETE FROM content_settings")
    with pytest.raises(psycopg.errors.CheckViolation):
        db.execute(insert, (schema, ["b", None]))


def test_every_location_has_a_time_zone(db, schema):
    insert = (
        "INSERT INTO locations (google_location_id, google_account_id, title, time_zone, raw, first_seen_at, last_seen_at, "
        "updated_at) VALUES (%s, '111', 'A Spa', %s, '{}', now(), now(), now())"
    )
    with pytest.raises(psycopg.errors.NotNullViolation):
        db.execute(insert, ("9002", None))
    with pytest.raises(psycopg.errors.CheckViolation):
        db.execute(insert, ("9003", " "))


def test_rule_recipients_are_an_array_of_at_most_twenty(db, schema):
    insert = "INSERT INTO notification_rules (event_type, recipients, created_at, updated_at) VALUES (%s, %s, now(), now()) RETURNING id"
    two = db.execute(insert, ("escalation", ["b@example.com", "a@example.com"])).fetchone()[0]
    assert one(db, f"SELECT recipients FROM notification_rules WHERE id = {two}") == ["b@example.com", "a@example.com"]
    # No list named: an empty one.
    unnamed = one(
        db,
        "INSERT INTO notification_rules (event_type, created_at, updated_at) VALUES ('system_problem', now(), now()) RETURNING recipients",
    )
    assert unnamed == []
    with pytest.raises(psycopg.errors.CheckViolation):
        db.execute("UPDATE notification_rules SET recipients = ARRAY['a@example.com', NULL] WHERE id = %s", (two,))
    with pytest.raises(psycopg.errors.CheckViolation):
        db.execute(
            "UPDATE notification_rules SET recipients = %s WHERE id = %s",
            ([f"{i}@example.com" for i in range(21)], two),
        )


def test_report_sections_keep_their_order_and_take_only_known_keys(db, schema):
    insert = "INSERT INTO report_settings (location_id, format, sections, created_at, updated_at) VALUES (%s, %s, %s, now(), now())"
    db.execute(insert, (schema, "html", ["visibility", "summary"]))
    assert one(db, "SELECT sections FROM report_settings") == ["visibility", "summary"]
    db.execute("DELETE FROM report_settings")
    for format, sections in (
        ("html", ["summary", None]),
        ("html", ["summary", "pictures"]),
        ("html", []),
        ("docx", ["summary"]),
    ):
        with pytest.raises(psycopg.errors.CheckViolation):
            db.execute(insert, (schema, format, sections))
    # A report's own sections are held to the same keys, and a schedule's when it has any.
    with pytest.raises(psycopg.errors.CheckViolation):
        db.execute(
            "INSERT INTO reports (location_id, period_start, period_end, time_zone, status, format, sections, created_at, "
            "updated_at) VALUES (%s, '2026-10-01', '2026-10-31', 'UTC', 'building', 'html', %s, now(), now())",
            (schema, ["summary", None]),
        )
    schedule = (
        "INSERT INTO report_schedules (location_id, frequency, time_of_day, recipients, sections, created_at, updated_at) "
        "VALUES (%s, 'daily', '08:00', '{a@example.com}', %s, now(), now())"
    )
    db.execute(schedule, (schema, None))
    with pytest.raises(psycopg.errors.CheckViolation):
        db.execute(schedule, (schema, ["pictures"]))


def test_a_schedule_runs_at_a_minute(db, schema):
    insert = (
        "INSERT INTO report_schedules (location_id, frequency, time_of_day, recipients, created_at, updated_at) "
        "VALUES (%s, 'daily', %s, '{a@example.com}', now(), now())"
    )
    db.execute(insert, (schema, "08:30"))
    with pytest.raises(psycopg.errors.CheckViolation):
        db.execute(insert, (schema, "08:30:15"))


def test_the_knowledge_base_cannot_switch_auto_reply_on_or_name_an_unknown_language(db, schema):
    columns = (
        "reply_languages, fallback_language, signature, sign_off_name, length, example_replies, promos_allowed, "
        "contact_allowed, temperature, auto_reply_min_stars, auto_reply_delay_min_minutes, auto_reply_delay_max_minutes, "
        "auto_reply_window_start, auto_reply_window_end, auto_reply_enabled, auto_reply_daily_cap, auto_reply_pause_after_failures"
    )
    insert = f"INSERT INTO kb_reply_defaults ({columns}) VALUES (%s, %s, '', '', '{{}}', '{{}}', false, false, 0.7, 4, 0, 0, %s, '', %s, 10, 3)"
    for languages, fallback, start, enabled in (
        (["en"], "en", "", True),
        (["en", "fr"], "en", "", False),
        (["en"], "fr", "", False),
        (["en"], "en", "25:00", False),
    ):
        with pytest.raises(psycopg.errors.CheckViolation):
            db.execute(insert, (languages, fallback, start, enabled))
    db.execute(insert, (["en", "zh"], "en", "09:00", False))


def test_a_database_gets_the_baseline_with_every_switch_off(db):
    assert migrate.apply_migrations(db, migrate.load_migrations(SHIPPED))[0] == 1
    assert one(db, "SELECT name FROM schema_migrations WHERE version = 1") == "baseline"
    assert one(db, "SELECT count(*) FROM system_settings WHERE NOT posting_enabled AND NOT email_sending_enabled") == 1


@pytest.mark.parametrize(
    ("files", "message"),
    [
        (["0001_a.sql", "0003_c.sql"], "migration 0002 is missing"),
        (["0001_a.sql", "0001_b.sql"], "two migrations have number 0001"),
        (["0001_Bad-Name.sql"], "named NNNN_lower_case_name.sql"),
        (["1_a.sql"], "named NNNN_lower_case_name.sql"),
    ],
)
def test_file_names_are_checked(tmp_path, files, message):
    for name in files:
        (tmp_path / name).write_text("SELECT 1")
    with pytest.raises(migrate.MigrationError, match=message):
        migrate.load_migrations(tmp_path)


def test_other_files_in_the_folder_are_left_alone(tmp_path):
    (tmp_path / "0001_a.sql").write_text("SELECT 1")
    (tmp_path / "README.md").write_text("notes")
    assert [m.name for m in migrate.load_migrations(tmp_path)] == ["a"]


def test_the_command_applies_and_reports(db_url, db, tmp_path, monkeypatch, capsys):
    (tmp_path / "0001_a.sql").write_text("CREATE TABLE a (id int)")
    monkeypatch.setenv("PONI_DATABASE_URL", db_url)
    monkeypatch.setenv("PONI_MIGRATIONS_DIR", str(tmp_path))
    monkeypatch.setenv("HOME", str(tmp_path))  # no local engine.env

    assert cli.main(["migrate", "--status"]) == 0
    assert "0 migration(s) applied, 1 pending" in capsys.readouterr().out
    assert cli.main(["migrate"]) == 0
    assert "applied migration 0001_a" in capsys.readouterr().out
    assert cli.main(["migrate"]) == 0
    assert "0 applied now, 1 in total" in capsys.readouterr().out
    assert one(db, "SELECT count(*) FROM a") == 0


def test_an_unreachable_database_is_one_line_and_exit_1(tmp_path, monkeypatch, capsys):
    (tmp_path / "0001_a.sql").write_text("SELECT 1")
    monkeypatch.setenv("PONI_DATABASE_URL", "postgresql://poni:poni@127.0.0.1:1/poni")
    monkeypatch.setenv("PONI_MIGRATIONS_DIR", str(tmp_path))
    monkeypatch.setenv("HOME", str(tmp_path))
    assert cli.main(["migrate"]) == 1
    err = capsys.readouterr().err
    assert err.startswith("database: ") and err.count("\n") == 1
