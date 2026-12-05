# Runbook: every workflow on made-up data, against the Google mock

The engine can run against `poni-tools mock-google`, a local mock of the Google APIs it uses (D-087), instead of Google. The mock serves made-up businesses (the knowledge base's test clients) and made-up reviews, takes the engine's replies, gives a report its visibility numbers, answers the Google Places read of a place's time zone (so a discovered location gets its zone; any API key will do), and keeps the email the engine sends in an outbox. Its test portal is where a person posts, edits and removes reviews.

Everything below runs next to a normal local setup without touching it: the mock engine gets its own database, its own config file and its own ports (engine 8081, dashboard 5174, mock 8090). Never point the mock engine at the real database or at `~/.config/poni-gbp/engine.env`; the engine refuses to start when a database and the mock setting disagree, in either direction.

What the mock does not do: Pub/Sub (the engine polls), Google sign-in (development sign-in instead), Cloud Storage (a local folder instead), local posts (the dashboard says posts are unavailable), and any of Google's delete endpoints.

## Once: a database and a config file

From the repository root, with the development PostgreSQL running (`docker compose -f deploy/docker-compose.dev.yml up -d --wait db`):

```bash
docker compose -f deploy/docker-compose.dev.yml exec db createdb -U poni poni_mock
```

The config file, `~/.config/poni-gbp/mock.env` (mode 600). The OAuth client's id and secret are any text: the mock accepts them. The public bucket is a folder.

```bash
umask 077 && mkdir -p ~/.local/state/poni-gbp/mock-public && cat > ~/.config/poni-gbp/mock.env <<EOF
PONI_DATABASE_URL=postgresql://poni:poni@127.0.0.1:55432/poni_mock
PONI_HTTP_PORT=8081
PONI_PUBLIC_URL=http://localhost:5174
PONI_DEV_LOGIN_EMAIL=dev@localhost
PONI_INITIAL_ADMIN_ACCOUNT=dev@localhost
PONI_SECRET_KEY=$(openssl rand -base64 32)
PONI_GOOGLE_MOCK_URL=http://127.0.0.1:8090
PONI_CONNECTIONS_OAUTH_CLIENT_ID=mock-client
PONI_CONNECTIONS_OAUTH_CLIENT_SECRET=mock-secret
PONI_SIGNIN_DOMAIN=example.com
PONI_LOCATION_DISCOVERY_INTERVAL_S=60
PONI_REVIEW_POLL_TICK_S=10
PONI_REVIEW_POLL_INTERVAL_S=60
PONI_REVIEW_FULL_SYNC_INTERVAL_S=300
PONI_ANALYSIS_TICK_S=10
PONI_STAFF_CHECK_INTERVAL_S=60
PONI_DIRECTORY_ROLE_ACCOUNT_OU=/Role Accounts
PONI_DIRECTORY_ADMIN_GROUP=gbp-admins@example.com
PONI_PUBLIC_BUCKET=$HOME/.local/state/poni-gbp/mock-public
PONI_PUBLIC_FOLDER_URL=http://127.0.0.1:8088
EOF
```

`PONI_SIGNIN_DOMAIN=example.com` is for the Workspace directory's connection, which is refused for an address outside the sign-in domain, and for making the directory's people users (step 8); the mock's administrator is `mock-owner@example.com`, and development sign-in does not read the setting. `PONI_STAFF_CHECK_INTERVAL_S=60` runs the staff check every minute instead of every five (60 is the shortest it takes), and `PONI_REVIEW_POLL_INTERVAL_S=60` polls each location's reviews every minute instead of every two (D-037 point 5; 60 is the shortest it takes too). `PONI_DIRECTORY_ROLE_ACCOUNT_OU=/Role Accounts` names the unit of the mock's role account (step 9). `PONI_INITIAL_ADMIN_ACCOUNT=dev@localhost` makes development sign-in's person the initial admin (D-127 point 4; the address is accepted outside the sign-in domain because it is `PONI_DEV_LOGIN_EMAIL`), so that the person walking through can connect the accounts and change the settings only an admin may change. `PONI_DIRECTORY_ADMIN_GROUP=gbp-admins@example.com` is the mock's one group, whose members the staff check makes admins (step 10). No Places key is needed against the mock: the engine sends a fixed stand-in, and the mock takes any key.

The public folder is served on 127.0.0.1:8088 so that the dashboard can show a report's page (D-104 point 15). Start the server once (from the repository's root):

```bash
mkdir -p ~/.local/state/poni-gbp/mock-public
PONI_PUBLIC_FOLDER=$HOME/.local/state/poni-gbp/mock-public docker compose -f deploy/docker-compose.dev.yml --profile public up -d public
```

For analysis, drafts and report summaries, add a model provider as in `engine.env` (`PONI_LLM_<NAME>_BASE_URL`, `_API_KEY`, `_PROTOCOL`). The real model is the point of the exercise; it costs a few cents.

Migrate and seed the mock database, which also writes its AI settings (from `tools/`):

```bash
uv run poni-tools --config ~/.config/poni-gbp/mock.env setup
```

## Start the three programs

Each in its own terminal. The mock (from `tools/`; `--reset` starts again from the made-up data):

```bash
uv run poni-tools mock-google
```

The engine (from `engine/`):

```bash
./build/macos-llvm/poni-gbp-engine --config ~/.config/poni-gbp/mock.env
```

The dashboard, from the web app's repository (`poni-gbp-manager-web`, D-096 point 1). Its dev server forwards `/api` to the engine `PONI_ENGINE_URL` names, here the mock engine on port 8081:

```bash
PONI_ENGINE_URL=http://127.0.0.1:8081 npm run dev -- --port 5174 --strictPort
```

The test portal is http://127.0.0.1:8090/, the dashboard http://localhost:5174. Every dashboard page shows an orange band saying it runs against the mock. The first start marks `poni_mock` as a mock database; from then on it starts only with `PONI_GOOGLE_MOCK_URL`.

## Walk through

1. **Connect the accounts.** Sign in to the dashboard with development sign-in and connect the GBP account. The mock's consent page approves at once and sends the browser back, and the dashboard shows it connected. Do the same for the sending mailbox. The mock signs both in as `mock-owner@example.com`, which the dashboard shows as the connected account. Then connect the Workspace directory: the connection asks for the scope that reads a group's members as well as the one that reads the users, and the mock grants both. It signs in as `mock-owner@example.com` again, a delegated administrator, whom the engine finds in the made-up directory's list before it stores the token; the portal's "Workspace directory" section lists the made-up staff.
2. **Switch the locations on.** Within a minute the dashboard lists the mock's businesses as locations, all switched off: a location does nothing until a person switches it on (D-102). Each arrives with its time zone, which discovery read from the mock's Places when it added the location (D-109); the zone is read-only and there is nothing to set. Give each its industry (`food_beverage` for Golden Harbor Buffet, `wellness` for Willow Moon Head Spa) and switch it on; no client is needed (a client only groups locations, if you want one; its required account manager is a person of the made-up directory, such as `mock-owner@example.com`, so connect the Workspace directory first, D-102 point 12). Switching on starts a full sync, which brings in the made-up reviews, two of them with a reply the owner wrote, which the engine never posts over.
3. **Post a review** in the portal: location, a made-up name, stars, text (or none). The engine finds it at the location's next poll (`PONI_REVIEW_POLL_INTERVAL_S=60` in `mock.env`: every minute) and analyzes it and writes a draft for approval.
4. **Approve and post.** Switch posting to Google on (off after installation, also in a mock database), then approve the draft. The reply shows in the portal under the review, marked as posted by the engine, and the engine confirms it on its next read. To see the engine wait for a reply Google has not shown yet, set the portal's delay to, say, 120 seconds first.
5. **Edit and remove.** In the portal, **Edit** a review (new text or stars): the engine sees an edited review at the next poll, and an edited review always goes to the approval queue. **Delete** one: at the next full sync (5 minutes with the settings above) the engine asks for it, the mock answers `NOT_FOUND`, and the review is marked removed.
6. **Email.** Switch email sending on and add a notification rule; what the engine sends lands in the portal's **Outbox**, not in anyone's mailbox.
7. **A report.** Generate a report of a location for last month. The period's days are the location's own, in the time zone it was discovered with. Its visibility part (views, calls, search keywords) comes from the mock's made-up numbers, which are the same each time for the same days. Its page goes into the public folder when the report is built and opens in the dashboard, served from 127.0.0.1:8088. With a schedule of the location that names a recipient (it may be switched off) and sending switched on, sending the report puts one email per recipient into the portal's **Outbox**, each with the page's address (D-104). Discarding it moves the page to `a/` in the public folder: the address in those emails stops opening, and the dashboard shows the report from its archive. It cannot be undone.
8. **A new colleague, from the directory to leaving.** With the Workspace directory connected (step 1: the connection is what puts the mock's administrator in the list the staff check needs), **Add a person** in the portal's "Workspace directory" section, say Robin Newhire, `robin.newhire@example.com`. Assign them an escalation with the dashboard's picker, which finds them in the directory and makes them a user (an escalation comes from a review that tells of a guest who was hurt, posted as in step 3). Then, in the portal, **Suspend** them: within two minutes (the scheduler's tick and a worker) the staff check disables them, the Outbox has its notification (with a `system_problem` rule from step 6), `GET /api/users?status=all` lists them as `disabled`, and the escalation still shows them as its assignee, `disabled`: a disabled colleague stays visible as inactive. **Unsuspend** them: within two minutes they are active again. **Delete** them: disabled again. The person cannot sign in against the mock, which does no Google sign-in, so this shows everything but the first sign-in; the engine's tests show that the first sign-in finds the same user.
9. **A role account (D-106).** The made-up directory holds Front Desk, `front.desk@example.com`, in the unit `/Role Accounts`, the one `mock.env` names. `GET /api/users/directory?q=desk` does not list it. **Move** someone in the portal (Robin from step 8, say) to `/Role Accounts`: within two minutes the staff check marks them, `GET /api/users?status=all` no longer lists them, and assigning them an escalation answers 409 `user_role_account`. **Move** them back to `/`: they are listed and can be assigned again.
10. **Admins (D-127).** The portal's "Workspace directory" section names the admin group, `gbp-admins@example.com`, and marks its members; Avery Stone, `avery.stone@example.com`, is one from the start. Make Avery a user the way step 8 does. Within two minutes the staff check reads the group, and `GET /api/users?status=all` shows `"role": "admin"` for them (the dashboard shows roles once the web app follows). **Take out of admin group** in the portal: after the next run they are `"role": "staff"`; **Add to admin group** makes them admin again. To see a staff member refused: take `PONI_INITIAL_ADMIN_ACCOUNT` out of `mock.env`, restart the engine and sign in again (development sign-in's row becomes staff at its sign-in), and open the notification rules: the dashboard says "Only an administrator can do this". Put the line back, restart the engine and sign in again to be admin once more.

## Afterwards

Stop the three programs. The mock keeps its data in `~/.local/state/poni-gbp/mock-google.json`; start it with `--reset` for a fresh set. To start from nothing, drop the database (`docker compose -f deploy/docker-compose.dev.yml exec db dropdb -U poni poni_mock`), create it again and run the mock with `--reset`: a token the engine stored for an old mock is refused by a new one, so connect again on the status page.
