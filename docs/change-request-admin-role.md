# Change request: an admin role from a Workspace group

| | |
|---|---|
| Status | Design agreed 2026-12-05 and recorded as D-127 (with D-007, D-042 and D-106 changed to match). Not built. |
| For | Engine builder. The web app follows from the message in section 8. |
| Contract | `api/openapi.yaml` on `main` |
| Release order | Engine first, then the web app. The phone app has not shipped, so its side needs nothing yet. |
| Schema | Nothing is deployed yet, so this is an edit of `0001_baseline.sql` (D-117) |

## 1. Summary

Users get one of two roles, `admin` or `staff`. The admins are the members of one Workspace group, plus one break-glass address from the configuration. The staff check reads the group in the run it already makes every five minutes. Some global parts of the system become admin-only, and a signed-in user who is not an admin gets a 403 `admin_only` from them.

| Change | Where |
|---|---|
| `users.role` (`admin` or `staff`) | baseline schema |
| Two settings: `PONI_DIRECTORY_ADMIN_GROUP`, `PONI_INITIAL_ADMIN_EMAIL` | `load_config`, `deploy/`, `engine.env` examples |
| The staff check reads the group's members and writes the roles | `jobs` (staff check), `connectors/workspace`, `repo::apply_staff_check` |
| The Workspace connection asks for one more read-only scope and checks that the group can be read | `http/connect.cpp` |
| `Access::admin` and the 403 `admin_only` | `http/router.hpp`, `AuthService::authorize` |
| The audit log, filtered for staff | `repo` for the audit log |
| `User.role`, `Session.user.role`, `WorkspaceStatus.admin_group` | spec, `domain/models.hpp` |
| One more outbound GET | `http::why_refused`, `OutboundDirectory.*` |
| The group in the mock | `tools/` `mock-google` |

No member of a request or a response is removed or renamed. The admin routes gain a 403.

## 2. Why

Some parts of the system act on everything at once: who is told what, which Google accounts are connected, which models run, and the switches for posting and email. A mistake there reaches every client. Only the people the owner chooses should change them. D-127 holds the reasons for using a group rather than roles managed in the engine.

## 3. Behavior

### 3.1 Who is an admin

- A user is `admin` when the group `PONI_DIRECTORY_ADMIN_GROUP` lists their Directory id (their `google_sub`) as a member of type `USER`, directly or through a nested group, **and** the user is active and not a role account (D-106 point 11). Everyone else is `staff`.
- `PONI_INITIAL_ADMIN_EMAIL` is admin whenever its user is active, whatever the group says. Its sign-in writes `admin` in the sign-in's transaction, with an audit entry by `system:bootstrap` when the value changes. The staff check never makes it `staff` while it is active.
- If `PONI_DIRECTORY_ADMIN_GROUP` is unset, the group is not read and only the initial admin is admin.
- A new user row (sign-in, `POST /api/users`) is `staff`. A member of the group who signs in for the first time is `staff` until the next run.
- A development sign-in row (`dev:<address>`) is never judged by the staff check. It is admin only as the initial admin; in development and for the mock, set `PONI_INITIAL_ADMIN_EMAIL` to `PONI_DEV_LOGIN_EMAIL`.

### 3.2 The staff check

The same job and the same run as D-106 point 4. There is no new job and no new schedule.

1. After reading the users list, read `GET https://admin.googleapis.com/admin/directory/v1/groups/{group}/members?includeDerivedMembership=true&maxResults=200`, every page, with Google's `pageToken`. Use the same `google::Api` and limiter as the users list.
2. A run changes no role unless both lists were read whole and the users list passes D-106 point 5 (the connected administrator is in it, through the connection still stored).
3. Otherwise, in the run's one transaction, with the rows locked as for a disable: set `users.role` for every user whose `google_sub` is a Google id. Each change gets an audit entry `user.role_change` by `system:workspace`, with `before` and `after`, plus a `system_problem` event naming the person (subject: who became or stopped being an admin).
4. Disabling a user in a run also makes them `staff`, so a re-enabled person comes back as `staff` until the group says otherwise.
5. If the run could not read the group, it changes no role. It says so on the status page (`WorkspaceStatus.last_error`), and staff are told once a day, as when the users list can't be read. Status changes from the users list still go ahead: the two lists decide different things.

### 3.3 Connecting the Workspace account

- The `workspace` connection asks for `https://www.googleapis.com/auth/admin.directory.group.member.readonly` beside `admin.directory.user.readonly`. That scope is read-only.
- The token is stored only if both scopes were granted and, when `PONI_DIRECTORY_ADMIN_GROUP` is set, a first page of the group's members can be read with it. A new refusal code says why (e.g. `admin_group_unreadable`). It is shown on the status page like the other `connect_error` codes.
- `deploy/README.md`: the custom admin role gets "Groups: Read" beside "Users: Read". The group should be a Workspace **security group**. After this release, the Workspace account has to be connected again.

### 3.4 Admin-only routes

`RouteInfo` gets a third access level, `Access::admin`. `AuthService::authorize` checks it after the session and CSRF checks and before the body is read. The order of answers:

1. No session or a bad one: 401 `unauthenticated` (unchanged).
2. A cookie session without a good CSRF token or Origin: 403 `csrf_token_invalid` / `forbidden_origin` (unchanged).
3. Signed in, not an admin, on an admin route: **403 `admin_only`**, message "Only an administrator can do this."

The refusal is logged at `info` with the user id and the action, not audited (it changed nothing).

| Admin-only | Operation |
|---|---|
| `notification_rules.*` | `listNotificationRules`, `createNotificationRule`, `getNotificationRule`, `updateNotificationRule`, `deleteNotificationRule` |
| `connections.start` | `startConnection` |
| `connections.callback` | `finishConnection`: the route stays `anonymous` (Google redirects to it), but it stores nothing unless the user who started the attempt is still an admin. Otherwise it redirects with `connect_error=admin_only` |
| `ai_settings.read`, `ai_settings.update` | `getAiSettings`, `updateAiSettings` |
| `system_settings.update` | `updateSystemSettings` (posting and sending email) |
| `auto_reply.resume` on the system route | `resumeAllAutoReply`. The location's own `resumeLocationAutoReply` stays open; the two share an action name, so access is set per route, not per action |

Everything else stays open to staff, including `getSystemStatus`, `getSystemSettings`, `getAiUsage`, the AI calls, `listNotificationDeliveries`, users and the directory, clients, and everything of a location (its switches, settings, auto-reply pause, go-live tests, posts, replies, reports).

`AdminRoutes.*` (unit test) walks the router's whole table and holds the set of `Access::admin` routes equal to a list written in the test, so a new global route can't be added as `user` unnoticed.

### 3.5 The audit log

- An admin reads every entry.
- Staff read only entries with `location_id IS NOT NULL OR object_type = 'client'`, whatever filters they send. The repository applies this from the principal, so a staff request for other entries returns an empty page, not a 403.
- The filter reads the principal's `visible_locations` (3.6), which is "every location" for everyone today.

### 3.6 Ready for per-location access (not built)

Later, staff will see only the locations they are assigned, and admins every location (D-127 point 9). Prepare for it with only this:

- `http::Principal` gets `visible_locations` (an optional set of location ids: none means every location), set by `authorize`. Today it is none for everyone.
- The audit filter (3.5) takes it as a parameter, so adding locations to it later is a one-place change there.
- Don't give admins rows of locations, and don't add an "all locations" flag. An admin sees every location because of the role.

Nothing else reads it yet. Don't build assignments, a table for them, or filters on other lists.

### 3.7 The role in the API

- The role is read with the session (`repo::find_session` already joins `users`), so a change counts from the next request. No session ends because of a role change.
- `Principal` carries the role.

## 4. API contract

| Change | Detail |
|---|---|
| `User.role` | New required member, enum `admin`, `staff`. On every `User` the engine returns, so `Session.user` has it too |
| `components/responses/AdminOnly` | New: 403, code `admin_only`. Added to every operation in the 3.4 table except `finishConnection` (a redirect) |
| `finishConnection` | `connect_error=admin_only` and `connect_error=admin_group_unreadable` added to the list of codes |
| `WorkspaceStatus.admin_group` | New required member, `[string, "null"]`: the group's address from `PONI_DIRECTORY_ADMIN_GROUP`, null when unset. `last_error`'s description also covers "could not read the admin group" |
| `listAuditLog` | Description: staff read only entries that name a location or are about a client |
| `AuditEntry.action` / `object_type` descriptions | `user.role_change` (object `user`) |
| `NotificationEventType` description | The `system_problem` for a role change: its subject and the ids its push carries |
| Each admin-only operation's description | One line: "Admins only (D-127)" |

## 5. Engine work

1. Spec first (section 4), `npm run lint`.
2. Baseline: `users.role text NOT NULL DEFAULT 'staff' CHECK (role IN ('admin', 'staff'))`. Then recreate the development database (D-117).
3. Config: both settings in `load_config`. The group's address is a plain email address; the initial admin is an address of the sign-in domain. `deploy/` Compose files and the env examples name them; `docs/runbook-google-mock.md` sets the initial admin to the dev login address.
4. Connector: a read of the group's members in `connectors/workspace`, all pages, through `google::send`. `http::why_refused` takes the one new GET shape: the group key as one plain segment, no other query parameter. Add refused shapes to `write_path_test.cpp` and keep `OutboundDirectory.*` green.
5. Staff check: 3.2, in `repo::apply_staff_check` and its job. Tests in `integration/staff_check_test.cpp` and `StaffCheckApply.*`:
   - a member becomes admin
   - a removed member becomes staff
   - a nested member counts
   - an unreadable group changes no role but still changes statuses
   - a disable takes the role away
   - a role account in the group stays staff
   - the initial admin stays admin when not in the group
   - an unset group makes everyone but the initial admin staff
6. Sign-in: the initial admin's `admin` written in the sign-in's transaction (`repo::upsert_user`), audited by `system:bootstrap` on a change. Test in `Auth.*`.
7. Connect: 3.3, with tests through `FakeHttp`.
8. Authorization: `Access::admin`, the 403, the callback's check, `AdminRoutes.*`, and a test per admin route that staff get 403 and an admin gets through (one parameterized test is enough).
9. Audit log: 3.5 and `visible_locations` (3.6), with tests for staff and admin.
10. Mock (`tools/` `mock-google`): serve the members endpoint for one group with one made-up admin, and portal actions to add a user to the group and take one out. Update `docs/runbook-google-mock.md`. The tools' tests cover the endpoint.
11. Docs, when it ships:
    - `CLAUDE.md`: a rule bullet under "People, sessions and accounts" naming `authorize`, `AdminRoutes.*` and the staff check as the one writer of `users.role`. Also the outbound list in "Writes outside the engine" (two GETs of the Workspace directory).
    - `docs/architecture.md`: replace "One role" (section on sign-in).
    - `deploy/README.md`: the group, the "Groups: Read" privilege, the two settings, connecting again.
    - Remove this file and the work item.
12. `npm run check:contract` against the running engine, signed in as the initial admin.

## 6. Owner's steps after release

1. Create the security group in Workspace and add the admins.
2. Add "Groups: Read" to the custom admin role.
3. Set `PONI_DIRECTORY_ADMIN_GROUP` and `PONI_INITIAL_ADMIN_EMAIL`.
4. Sign in as the initial admin and connect the Workspace account again.

## 7. To check before building

- Whether a custom admin role with only "Users: Read" and "Groups: Read" can call `members.list` with `includeDerivedMembership=true`, and whether nested members from another domain are returned or refused. The `hasMember` docs require one domain for nested checks; the `members.list` docs don't say.
- How the API returns a member whose user is suspended (its `status` field), so that the mock serves the same.

## 8. Message to the web app (the builder writes it)

**Once the engine change is merged**, write a message for the web app's builder that they can act on without reading this file. Put it in the response file, ready to copy. It must say:

- where the spec is (`api/openapi.yaml` on `main` of this repository)
- every member added (`User.role`, `WorkspaceStatus.admin_group`), every new answer (403 `admin_only` and on which operations, the two new `connect_error` codes) and the audit log's narrower result for staff
- what the client must do:
  - hide or disable admin-only screens and actions for staff by reading `Session.user.role`
  - still handle a 403 `admin_only` (the role can change between page loads), by telling the user they need an administrator and reloading the session
  - show each user's role on the users page, read-only (roles are changed in the Workspace group, not in the dashboard)
  - show `admin_group` on the status page beside the Workspace connection
  - show the two new connection errors
- that nothing is removed or renamed.

The owner forwards it to the web app; nothing in this repository changes the web app. The phone app needs no message yet.

## 9. Not included

- Assigning staff to locations (D-127 point 9: only `visible_locations` is prepared).
- Changing a role in the engine or the dashboard (D-127 point 2).
- A "check now" for the staff check (D-106 point 10).
- Whether admin routes take the phone app's token (D-127 point 8).
