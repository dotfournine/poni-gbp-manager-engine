# Deployment

One Linux VM runs everything with Docker Compose (architecture section 7):

| Service | What it does |
| ------- | ------------ |
| `caddy` | HTTPS with automatic certificates, the dashboard's files, `/api` forwarded to the engine. The only service reachable from outside |
| `engine` | The API, the scheduler and the job workers: a daemon that takes no command (D-079) |
| `migrate` | `poni-tools migrate`: applies database migrations, then exits |
| `seed` | `poni-tools seed`: downloads the knowledge archive that `poni.env` names, checks it and seeds it, then exits (FR-13). The engine waits for both |
| `db` | PostgreSQL 17, data in a Docker volume |
| `backup` | `pg_dump` every night, kept on the server for 14 days and copied to a Cloud Storage bucket |

Files: [`docker-compose.prod.yml`](docker-compose.prod.yml), [`Caddyfile`](Caddyfile) (mounted into the web image), [`backup/`](backup/), [`poni.env.example`](poni.env.example), [`build-images.sh`](build-images.sh). The `migrate` and `seed` services run the tools image ([`tools/Dockerfile`](../tools/Dockerfile)). `docker-compose.dev.yml` is for local development only, and `docker-compose.trial.yml` for the local trial below.

Status: not deployed, and nothing has been created in Google Cloud (D-008 point 2). What is left, and what only a deployment can prove: [work-items](../docs/work-items.md), "First deployment".

## Decided (D-008 point 2)

- **The VM**: `e2-medium` (x86_64, 2 shared vCPU, 4 GB of memory). Region: close to the clients, for example `us-east4`.
- **The dashboard's web address**: `gbp.heyponi.com`. The owner adds an A record in the domain's DNS that points the name at the VM's static IP address.

## Decisions the owner still has to make

1. **When to deploy**, and who creates the Google Cloud resources (the owner in the console, or an AI session with `gcloud` after the owner has signed in).
2. **Where images are stored.** Suggested: an Artifact Registry Docker repository in the `poni-gbp` project (`us-docker.pkg.dev/poni-gbp/poni`).
3. **The backup bucket**: a name (suggested: `poni-gbp-backups`), and how long backups are kept (suggested: a lifecycle rule that deletes objects after 90 days).
4. **Who can reach the dashboard.** It is built to face the internet (Google sign-in limited to `heyponi.com`, sessions, attempt limits). Putting it behind Cloudflare Access or Tailscale as well is an optional extra layer (architecture section 8).
5. **The two Google OAuth clients** below have to be created by someone who can open the Google Cloud console of the project.
6. **The knowledge bucket**: a name (suggested: `poni-gbp-knowledge`). Archives are a few kilobytes each and are never replaced, so no lifecycle rule is needed.
7. **The public bucket** (D-085, D-104): for report pages and the photos and videos of local posts (suggested: `poni-gbp-public`). A report's numbers are kept in the database, not in a bucket. The bucket needs an exception to the project's domain-restricted sharing.

## One-time setup

### Google sign-in for staff (dashboard)

In the Google Cloud console, project `poni-gbp`: **Google Auth Platform → Clients → Create client**.

- Application type: **Web application**. Name: `PONI GBP Manager dashboard sign-in`.
- Authorized redirect URIs:
  - `https://<the dashboard address>/api/auth/google/callback` (production)
  - `http://localhost:5173/api/auth/google/callback` (local development)
- Authorized JavaScript origins: none needed.

The client ID and the client secret go into `PONI_SIGNIN_OAUTH_CLIENT_ID` and `PONI_SIGNIN_OAUTH_CLIENT_SECRET`: on the server in `/etc/poni-gbp/poni.env`, locally in `~/.config/poni-gbp/engine.env`. Never into the repository.

The existing app is "External" and "In production" with only the `business.manage` scope. Sign-in adds the scopes `openid`, `email` and `profile`, which need no Google review. The engine itself refuses every account that isn't a verified Google Workspace account of `heyponi.com` (`PONI_SIGNIN_DOMAIN`, D-033 point 2), so the app's audience setting doesn't have to change.

### Connecting the GBP managing account and the sending mailbox (dashboard)

The three accounts (the GBP managing account, the sending mailbox and the Workspace administrator) are connected in the dashboard by a signed-in person, each as the Google account that person picks in Google's account chooser; the engine checks it before it stores its token encrypted (D-079, D-100). The dashboard shows each connected address, the GBP one being the address clients invite to manage their profiles. To move to another account, connect that one: the new one replaces the old token. Locations the new GBP account does not manage show as lost after two discoveries.

This needs one OAuth client of type **Web application** in the same Google Auth Platform (**Clients → Create client**), with these **Authorized redirect URIs**:

- `https://<the dashboard address>/api/connections/gbp/callback`
- `https://<the dashboard address>/api/connections/gmail/callback`
- `https://<the dashboard address>/api/connections/workspace/callback`
- `http://localhost:5173/api/connections/gbp/callback`, `http://localhost:5173/api/connections/gmail/callback` and `http://localhost:5173/api/connections/workspace/callback` (local development)

Its ID and secret go into `PONI_CONNECTIONS_OAUTH_CLIENT_ID` and `PONI_CONNECTIONS_OAUTH_CLIENT_SECRET`. The dashboard's sign-in client above could carry these addresses too, but a client of its own keeps the two purposes apart: a refresh token belongs to the client that issued it, so replacing this client means connecting the three accounts again, and nothing else.

Until the GBP account is connected, the engine syncs nothing and the status page says so. Any signed-in admin can connect or replace an account; each time is in the audit log (`credential.store`).

#### The mailbox notifications are sent from

Notifications (escalations, approvals, system problems) are sent as email through the Gmail API from the mailbox connected on the status page, at the address its sign-in named (D-066, D-100); today that is `gbp@heyponi.com`. The engine needs a token of that mailbox with one permission, sending mail. Until the steps below are done, and after them until email sending is switched on in the dashboard, every notification is recorded in the delivery log as not sent and no email leaves.

In the Google Cloud console of the project (`poni-gbp`), signed in as someone who can edit it:

1. **APIs & Services → Library**: find **Gmail API** and enable it.
2. **Google Auth Platform → Data access → Add or remove scopes**: add `https://www.googleapis.com/auth/gmail.send` and save. Google lists it as a sensitive scope. The app is "External" and "In production", so until Google has verified the app for this scope, the consent screen shows "Google hasn't verified this app" and the sign-in goes on through **Advanced → Go to … (unsafe)**. That is acceptable for one mailbox of our own; verification is only needed to remove the warning. If the Workspace admin has restricted third-party apps, the app's client ID has to be marked as trusted in the Admin console (**Security → API controls → App access control**).

Then connect the sending mailbox in the dashboard. Pick `gbp@heyponi.com` (or whichever mailbox should send) in Google's account chooser and allow "Send email on your behalf". The engine takes the account that signed in, checks that the permission was granted, and stores the token encrypted under its own name (the GBP token is not touched). Connecting switches no sending on.

Last, in the dashboard: add at least one notification rule (for example system problems, every location, your own address), and switch email sending on. Sending is checked with the first real send of a report from the dashboard: it should arrive within a few seconds and show as sent in the delivery log.

#### The Workspace administrator the staff check asks as

The staff check (D-106) reads the Workspace directory's list of users, and the members of the admin group (D-127), as a connected administrator of the Workspace, with the read-only scopes `https://www.googleapis.com/auth/admin.directory.user.readonly` and `https://www.googleapis.com/auth/admin.directory.group.member.readonly`. The account should hold a custom admin role with **Users → Read** and **Groups → Read** and nothing more, not be a super admin, and its address must be of the sign-in domain (`PONI_SIGNIN_DOMAIN`).

In the Google Cloud console of the project, signed in as someone who can edit it:

1. **APIs & Services → Library**: find **Admin SDK API** and enable it.
2. **Google Auth Platform → Data access → Add or remove scopes**: add `https://www.googleapis.com/auth/admin.directory.user.readonly` and `https://www.googleapis.com/auth/admin.directory.group.member.readonly` and save. If Google lists it as a sensitive scope, the consent screen shows the same "Google hasn't verified this app" warning as for `gmail.send`, which is acceptable for one account of our own.

In the Google Admin console, as a super administrator of the Workspace:

3. **Account → Admin roles → Create new role**: a custom role with the Admin console privileges **Users → Read** and **Groups → Read** only. Assign it to the account that will connect, **for the whole organization** (the top organizational unit). A role given for one organizational unit lists only that unit, and the staff check disables everyone the list does not hold.
4. If third-party apps are restricted, mark the app's client ID as trusted (**Security → API controls → App access control**).

Before connecting, everyone who uses the engine signs in once with their account of the Workspace being connected: within five minutes of the connection, the staff check disables every user whose account is not in that Workspace's list, including anyone still signing in with an account of another Workspace.

The admins are the members of one Workspace **security group** (so that no outside group can be nested into it): create it, add the admins, and set its address as `PONI_DIRECTORY_ADMIN_GROUP`. Set `PONI_INITIAL_ADMIN_ACCOUNT` to one address of the sign-in domain: that person is admin whatever the group says, and on a new installation signs in first, before any connection exists, because only an admin can connect an account.

After the release that brings the admin role, connect the Workspace account again: its token lacks the group scope.

Then connect the Workspace directory in the dashboard, signing in as that account.

### Google Places: a new location's time zone

When the engine discovers a location, it reads the location's time zone once from Google Places, by the place id Google Business Profile gives it (D-109): one request of Place Details with the field mask `timeZone`, which Google bills as Place Details Pro. It needs an API key, not an OAuth token, and the engine refuses to start without one while `PONI_CONNECTIONS_OAUTH_CLIENT_ID` is set (the mock needs none).

In the Google Cloud console of the project, signed in as someone who can edit it:

1. **Billing** must be enabled for the project: Google Maps Platform takes no request from a project without it.
2. **APIs & Services → Library**: find **Places API (New)** and enable it (not the older "Places API").
3. **Google Maps Platform → Keys & Credentials → Create credentials → API key**. Under **API restrictions** keep **Places API (New)** only; under **Application restrictions** choose **IP addresses** and enter the VM's public address. A key restricted to the VM does not work from a laptop: develop against the mock, or with a key of its own.
4. Put the key into `PONI_GOOGLE_PLACES_API_KEY` in `/etc/poni-gbp/poni.env`.

### The VM

1. Create the VM with a static external IP address, a 20 GB disk or more, and firewall rules for TCP 80 and 443 (and UDP 443 for HTTP/3). Give it its own service account.
2. Grant that service account:
   - `roles/pubsub.subscriber` on the subscription `gbp-notifications-engine`
   - `roles/storage.objectCreator` on the backup bucket
   - `roles/storage.objectViewer` on the knowledge bucket (the `seed` service downloads the archive `poni.env` names)
   - `roles/storage.objectUser` on the public bucket ("The public bucket" below)
   - `roles/artifactregistry.reader` on the image repository

   The project has domain-restricted sharing; a service account of the same project is inside the organization, so these grants should not need a policy exception. To confirm when it is done.
3. Give the VM the access scope `cloud-platform` (or the Pub/Sub and Storage scopes), so the service account's roles apply.
4. Install Docker Engine with the Compose plugin.
5. Point the DNS record at the static IP address.
6. Create `/etc/poni-gbp/poni.env` from [`poni.env.example`](poni.env.example), owned by root with mode 600.

### The LLM (review analysis and drafts)

Set each model provider's three lines in `poni.env` (`PONI_LLM_<NAME>_BASE_URL`, `_API_KEY`, `_PROTOCOL`; what they mean: the root README, "Engine settings"). Staff choose the provider each task uses in the dashboard (D-059). `docker-compose.prod.yml` passes DashScope, OpenAI and Anthropic; another provider also needs its three lines there. A DashScope key only works with the address of its own region (D-059 point 1).

The go-live test's judge (D-074) is by default the provider named `anthropic`: `PONI_LLM_ANTHROPIC_BASE_URL=https://api.anthropic.com/v1`, its key, and `PONI_LLM_ANTHROPIC_PROTOCOL=anthropic`. A test sends the location's recent reviews to it, without the reviewer's name (D-074 point 10). The help with local posts is a task of its own, `posts`, which sends a location's recent reviews to its provider only when a person asks (D-088 point 11).

Each location is set up on its own page in the dashboard: its industry, its content, reply and report settings, and a report schedule with the recipients who should get the report (D-102, D-107, D-111). The engine copies nothing from one location to another.

### The knowledge base

Industry packs, voice templates, defaults and model prices are files in `knowledge/`, published as an archive to a Cloud Storage bucket and seeded from there (FR-13, D-078). Production does not need the code repository for an update, and no image is rebuilt.

One time: create the bucket (`gcloud storage buckets create gs://<bucket> --location=us --uniform-bucket-level-access`; the VM's read access is in "The VM" above), and put its name into `poni.env` as `PONI_KNOWLEDGE_BUCKET`.

To publish, on your own machine, from a clean checkout of `main`, signed in to Google (`gcloud auth application-default login`) as someone who may write to the bucket:

```bash
cd tools && uv run poni-tools publish --bucket <bucket>
```

It checks the knowledge base, packs it as `knowledge-<version>.tar.gz` (the version is the one in `knowledge/manifest.json`, for example `knowledge-20261115.tar.gz`), uploads it and prints the line for `poni.env`. It refuses a checkout that is not a clean `main`, a knowledge base with a problem (an incomplete pack, for example), and a name that is already in the bucket.

To run production on a published archive, set `PONI_KNOWLEDGE_ARCHIVE=<that name>` in `/etc/poni-gbp/poni.env` on the VM and run the seed service:

```bash
docker compose -f deploy/docker-compose.prod.yml --env-file /etc/poni-gbp/poni.env run --rm seed
```

It downloads the archive as the VM's service account, compares the version inside with its name, checks it again and replaces the knowledge tables in one transaction. The engine keeps nothing of the knowledge base in memory, so it can keep running and reads the new version on its next use. **Read what the seed prints**: when the update changed what the analyzer is told about an industry, it lists the switched-on locations that no longer auto reply until a new go-live test has passed, and those whose industry is gone; their go-live status is now `pending` (D-126). Going back is naming the older archive and running `seed` again.

### The public bucket

A report is shared as a page in a public bucket (D-085, D-104), which also holds the photos and videos of local posts under `p/`, because Google takes them only from a public address (D-088, D-101 point 6). The engine writes objects and moves a discarded report's page from `r/` to `a/`; it reads, lists and deletes nothing else.

The public bucket (`PONI_PUBLIC_BUCKET`):

```bash
gcloud storage buckets create gs://<public-bucket> --location=us --uniform-bucket-level-access
# Anyone may read an object whose name they know; nobody may list the bucket.
gcloud storage buckets add-iam-policy-binding gs://<public-bucket> --member=allUsers --role=roles/storage.legacyObjectReader
```

The bucket has no lifecycle rule (D-104 point 8): the retention is our own. Don't add one, and remove one that an older setup added (`gcloud storage buckets update gs://<public-bucket> --clear-lifecycle`).

- `allUsers` is outside the organization, so the binding needs an exception to domain-restricted sharing for this project (the organization admin), and public access prevention must not be enforced on the bucket.
- Do not grant `roles/storage.objectViewer` to `allUsers`: it includes listing, and a listing would give every report's address away. The names are the secret.
- Nothing leaves the bucket until the clean-up script exists (work-items, "Clean-up of old reports, posts and uploads"); the archive (`a/`) is kept for good.
- A post's photo or video (`p/<32 random bytes>.<ext>`) is stored exactly as it was uploaded, place and time a phone wrote into it included, and is public to anyone who has its address. The engine refuses an upload older than 360 days for a new post (`kMediaUsableFor`), which the clean-up script's period is to follow.
- With a folder in place of the bucket (development) a photo or video can be uploaded but no post with one can be approved: Google cannot fetch a file from a folder.
- A video may be 75 MB. Caddy sets no limit on a request's size; a proxy put in front that has one must allow 75 MB on `/api/local-post-media`. A video's upload to the bucket is given a minute and four more seconds for every megabyte.
- The dashboard shows a report by framing its page from the bucket (D-104 point 3). Caddy's Content-Security-Policy allows a frame to exactly `https://storage.googleapis.com/<public-bucket>/` and to nothing else, and Caddy reads the bucket's name from the same `PONI_PUBLIC_BUCKET` in `poni.env`: after changing it, restart the stack (`up -d`), Caddy as well as the engine. Nothing checks the name, and a value that is not a bucket's name changes the policy (a space adds a frame source, a `;` adds a directive), so read the header once after setting or changing it (`curl -sI https://<site address>/ | grep -i content-security-policy`) and see that it ends in `frame-src https://storage.googleapis.com/<public-bucket>/` with nothing after it.
- A report's row holds its object's name, not the bucket's. After `PONI_PUBLIC_BUCKET` is changed, every report's link points into the new bucket, and a discard finds no page there, calls the report discarded and leaves the page in the old bucket readable. So before changing the name, copy the objects to the new bucket, and afterwards delete the old bucket or what is under `r/` in it.

Without `PONI_PUBLIC_BUCKET` the engine builds no report (a person's "generate" is refused, and schedules start none) and takes no photo or video for a post.

## Building images

From a clean checkout of the commit to deploy, on a machine with Docker:

```bash
deploy/build-images.sh --push us-docker.pkg.dev/poni-gbp/poni/poni-gbp
```

This builds `…-engine`, `…-tools` and `…-backup` for both architectures and tags them with the commit. The web image (`…-web`: Caddy with the web app's build, D-096 point 1) is not built by this script, and nothing builds it yet (work-items, "The web image"); when its tag differs from the engine's, set `PONI_WEB_IMAGE_TAG` as well. It prints the two lines to put into `poni.env`. Without arguments it builds for the local machine only, which is what the trial below uses.

## Deploying

On the VM, with the repository's `deploy/` folder copied or checked out:

```bash
docker compose -f deploy/docker-compose.prod.yml --env-file /etc/poni-gbp/poni.env pull
```

```bash
docker compose -f deploy/docker-compose.prod.yml --env-file /etc/poni-gbp/poni.env up -d
```

`migrate` runs first, then `seed`; the engine starts when both have finished. Then, once, in the dashboard: sign in and connect the GBP managing account (above). The engine then discovers the locations within 15 minutes, or at once when a person asks for it.

Check:

- `https://<address>/api/health` answers `{"status":"ok",…}`.
- In the dashboard, the status page shows the knowledge base's version, the GBP token, location discovery and Pub/Sub green.
- Switch the locations on; their reviews arrive within a minute or two.

An update of the software is the same `pull` and `up -d` with a new `PONI_IMAGE_TAG`. An update of the knowledge base alone is a new `PONI_KNOWLEDGE_ARCHIVE` and `run --rm seed` (above).

## Backups and restore

The `backup` service writes `/backups/poni-<UTC time>.dump` at `PONI_BACKUP_TIME_UTC` (default 08:30 UTC, about 3:30 at night in New York), checks that the dump is readable, uploads it to `gs://$PONI_BACKUP_BUCKET/` as the VM's service account, and removes local dumps older than `PONI_BACKUP_KEEP_DAYS`. A failed night is logged as `BACKUP FAILED` and the schedule continues; `/backups/last-success` holds the time of the last good run.

Run one now:

```bash
docker compose -f deploy/docker-compose.prod.yml --env-file /etc/poni-gbp/poni.env run --rm backup once
```

Restore into the running database (this replaces what is there; stop the engine first):

```bash
docker compose -f deploy/docker-compose.prod.yml --env-file /etc/poni-gbp/poni.env stop engine
```

```bash
docker compose -f deploy/docker-compose.prod.yml --env-file /etc/poni-gbp/poni.env exec -T backup pg_restore --clean --if-exists --no-owner -d poni_gbp /backups/poni-<time>.dump
```

```bash
docker compose -f deploy/docker-compose.prod.yml --env-file /etc/poni-gbp/poni.env start engine
```

The stored GBP token is encrypted with `PONI_SECRET_KEY`. A backup is only fully usable together with that key, so keep a copy of `poni.env` somewhere safe that is not the VM and not the bucket.

## Trying the stack locally

With Docker Desktop, on any machine:

```bash
deploy/build-images.sh
```

Pack the knowledge base into a folder that stands in for the bucket:

```bash
(cd tools && uv run poni-tools pack --out ../deploy/.trial-knowledge)
```

```bash
PONI_SITE_ADDRESS=localhost PONI_IMAGE_TAG=$(git rev-parse --short=12 HEAD) PONI_DB_PASSWORD=localtrial PONI_SECRET_KEY=$(openssl rand -base64 32) PONI_HTTP_PORT=8088 PONI_HTTPS_PORT=8443 PONI_GOOGLE_CREDENTIALS=adc PONI_TRIAL_KNOWLEDGE=$PWD/deploy/.trial-knowledge PONI_KNOWLEDGE_BUCKET=/published PONI_KNOWLEDGE_ARCHIVE=$(ls deploy/.trial-knowledge) docker compose -p poni-gbp-trial -f deploy/docker-compose.prod.yml -f deploy/docker-compose.trial.yml up -d
```

Caddy serves `https://localhost:8443` with its own certificate (the browser warns once). Signing in isn't part of the trial: it needs the Google OAuth client and the real address. The trial shows that the stack starts, migrates, seeds the knowledge base from an archive, serves the dashboard with its security headers and forwards the API (`curl -k https://localhost:8443/api/health`). With a folder as the public bucket, or none, the dashboard shows no report here: its policy allows a frame only from the Cloud Storage bucket. Remove it with `docker compose -p poni-gbp-trial -f deploy/docker-compose.prod.yml -f deploy/docker-compose.trial.yml down -v`.
