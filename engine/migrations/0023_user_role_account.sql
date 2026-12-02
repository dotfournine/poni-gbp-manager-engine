-- D-115: a user whose Google account is in the Workspace's "Role Accounts" organizational unit (or a unit under it) is a
-- role account, not a person: it is not listed and cannot be assigned an escalation. The staff check writes the flag
-- from the directory's list on every run; until its first run every user is taken for a person.
ALTER TABLE users ADD COLUMN role_account boolean NOT NULL DEFAULT false;
