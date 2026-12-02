"""Database migrations: numbered SQL files in engine/migrations/, named NNNN_description.sql.

Each file runs once, in its own transaction, and is recorded in the
schema_migrations table together with a checksum. Until the first deploy
the one file, 0001_baseline, is edited in place and a development database
is made again (D-117); after it, a file that has been applied is never
edited and a new one is added instead. The engine applies
nothing: at start it only checks that nothing is pending (D-079).
"""

from __future__ import annotations

import contextlib
import hashlib
import re
from dataclasses import dataclass
from pathlib import Path

import psycopg

# Shared by every process that migrates this database: "ponigbp" + 1, as the engine used it.
ADVISORY_LOCK_KEY = 0x706F6E69_67627001

_FILE_NAME = re.compile(r"^(\d{4})_([a-z0-9_]+)\.sql$")


class MigrationError(Exception):
    pass


@dataclass
class Migration:
    version: int
    name: str  # the file name without the number and the extension
    sql: str
    checksum: str  # SHA-256 of the file


@dataclass
class Status:
    applied: list[int]
    pending: list[int]


def load_migrations(directory: Path) -> list[Migration]:
    """Reads and validates the directory: versions must run 1, 2, 3, ... with no gaps or duplicates."""
    directory = Path(directory)
    if not directory.is_dir():
        raise MigrationError(f"migrations directory {directory} not found")
    found: list[Migration] = []
    for path in directory.iterdir():
        if not path.is_file() or path.suffix != ".sql":
            continue
        match = _FILE_NAME.match(path.name)
        if not match or int(match[1]) < 1:
            raise MigrationError(f"{path.name}: migration files are named NNNN_lower_case_name.sql, starting at 0001")
        raw = path.read_bytes()
        found.append(Migration(int(match[1]), match[2], raw.decode("utf-8"), hashlib.sha256(raw).hexdigest()))
    found.sort(key=lambda m: m.version)
    for index, migration in enumerate(found):
        expected = index + 1
        if migration.version < expected:
            raise MigrationError(f"two migrations have number {migration.version:04}")
        if migration.version > expected:
            raise MigrationError(f"migration {expected:04} is missing")
    return found


def _ensure_table(conn: psycopg.Connection) -> None:
    conn.execute(
        """
        CREATE TABLE IF NOT EXISTS schema_migrations (
            version    integer     PRIMARY KEY,
            name       text        NOT NULL,
            checksum   text        NOT NULL,
            applied_at timestamptz NOT NULL DEFAULT now()
        )"""
    )


def _record(conn: psycopg.Connection, migration: Migration) -> None:
    conn.execute(
        "INSERT INTO schema_migrations (version, name, checksum) VALUES (%s, %s, %s)",
        (migration.version, migration.name, migration.checksum),
    )


def _status(conn: psycopg.Connection, migrations: list[Migration]) -> Status:
    applied = dict(conn.execute("SELECT version, checksum FROM schema_migrations").fetchall())
    status = Status([], [])
    for migration in migrations:
        checksum = applied.pop(migration.version, None)
        if checksum is None:
            status.pending.append(migration.version)
        elif checksum != migration.checksum:
            raise MigrationError(
                f"migration {migration.version:04}_{migration.name} was changed after it was applied. Until the first "
                "deploy the baseline is edited in place (D-117): make this database again. After it, add a new "
                "migration instead"
            )
        else:
            status.applied.append(migration.version)
    if applied:
        raise MigrationError(
            f"the database has migration {min(applied)} but the migration files don't; are these files older than "
            "the database? A development database migrated before the one baseline (D-117) is made again"
        )
    return status


def migration_status(conn: psycopg.Connection, migrations: list[Migration]) -> Status:
    """What is applied and what is not. Changes nothing: the table it may create is rolled back."""
    try:
        with conn.transaction():
            _ensure_table(conn)
            status = _status(conn, migrations)
            raise _Rollback
    except _Rollback:
        return status


class _Rollback(Exception):
    pass


def apply_migrations(conn: psycopg.Connection, migrations: list[Migration]) -> list[int]:
    """Applies every pending migration in order and returns the versions applied.

    Safe to run from two processes at once (advisory lock). Migrations applied
    before a failing one stay applied.
    """
    conn.execute("SELECT pg_advisory_lock(%s)", (ADVISORY_LOCK_KEY,))
    try:
        with conn.transaction():
            _ensure_table(conn)
            status = _status(conn, migrations)
        applied: list[int] = []
        for migration in migrations:
            if migration.version not in status.pending:
                continue
            try:
                with conn.transaction():
                    conn.execute(migration.sql.encode("utf-8"))
                    _record(conn, migration)
            except psycopg.Error as error:
                detail = str(error).strip().splitlines()[0] if str(error).strip() else type(error).__name__
                raise MigrationError(f"migration {migration.version:04}_{migration.name} failed: {detail}") from error
            applied.append(migration.version)
        return applied
    finally:
        # The lock goes away with the session if this fails.
        with contextlib.suppress(psycopg.Error):
            conn.execute("SELECT pg_advisory_unlock(%s)", (ADVISORY_LOCK_KEY,))


def connect(database_url: str) -> psycopg.Connection:
    # autocommit: every transaction above is opened explicitly. A dead host would otherwise be waited on for minutes.
    return psycopg.connect(database_url, autocommit=True, connect_timeout=5)
