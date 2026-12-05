# Work items

The engine's backlog: what is not built or not done yet, by area, the most urgent first. What was built is described in [architecture.md](architecture.md) and [decisions.md](decisions.md).

An item is removed when it ships. A change of direction is proposed to the owner and recorded as a new entry in [decisions.md](decisions.md); this file then follows it. Each item says what and why, what done looks like, and which rules in `CLAUDE.md` and which decisions it touches. "The owner's" marks an item only the owner can do or decide.

## Staff from the Workspace directory (D-106)

What is left is the owner's.

### Connect the real Workspace (the owner)

**What and why.** The staff check needs a Workspace administrator connected in production. The sign-in domain is `heyponi.com` (D-033 point 2); this waits for an administrator account of that Workspace to be set up. Nothing is built here.

**Owner's steps:** connect the administrator as `deploy/README.md` says ("The Workspace administrator the staff check asks as"), everyone signing in once first. Then one trial with a throwaway account of the real Workspace: make it and list the directory at once, to see how soon a new account is listed (a person missing from the list is disabled); suspend it, unsuspend it, delete it, restore it. The suspended account should be in the list with its flag and the deleted one not, as D-106 point 5 expects, before the check is relied on.

**Done when:** an administrator of the real Workspace is connected, and the trial's answers are what D-106 point 5 expects.

**Touches:** `deploy/README.md`; D-033 point 2; D-106 points 2 and 5.

## Admin role from a Workspace group (D-127)

### Build the admin role

**What and why.** Two roles, `admin` and `staff`. The admins are the members of one Workspace group, read by the staff check, plus `PONI_INITIAL_ADMIN_EMAIL`. The notification rules, the connections, the AI settings, the change of the system settings, the lift of the global auto-reply pause, and audit entries that are neither a location's nor a client's become admin-only. The whole request is the owner's `change-request-admin-role.md`, kept outside the repository.

**Done when:** the request's section 5 is built and its checks pass, and the message to the web app (its section 8) is written.

**Touches:** `AuthService::authorize`, `repo::apply_staff_check`, `http::why_refused`, `connect.cpp`, the mock; D-007, D-042, D-106, D-127.

### Make the admin group (the owner)

**What.** After the release: create the security group and add the admins, give the custom admin role "Groups: Read", set `PONI_DIRECTORY_ADMIN_GROUP` and `PONI_INITIAL_ADMIN_EMAIL`, and connect the Workspace account again.

**Done when:** the status page shows the group, and an admin and a staff member see what D-127 point 5 says.

**Touches:** `deploy/README.md`; D-106 point 2, D-127 points 2 to 4.

## First deployment

The system runs locally only, and the first deployment waits for the owner (D-008 point 2); the VM type (`e2-medium`) and the address (`gbp.heyponi.com`) are decided.

### The owner's decisions for the deployment

**What.** The open list in `deploy/README.md`, "Decisions the owner still has to make". The organization admin also still has to restore the domain-sharing policy on the Google Cloud project, with the exception the public bucket needs.

**Done when:** each point has an answer in `deploy/README.md` and the resources exist.

**Touches:** D-008, D-085.

### The web image

**What.** `docker-compose.prod.yml` runs `${PONI_IMAGE_PREFIX}-web` (Caddy with the web app's built `dist/`, this repository's `deploy/Caddyfile` mounted over it), and the local trial needs it too, but nothing builds it: `deploy/build-images.sh` builds the engine, tools and backup images, and the web app's repository has no Dockerfile. Someone must build the web image that `docker-compose.prod.yml` expects, and the two sides must agree on who changes the Caddyfile (its Content-Security-Policy follows what the web app loads).

**Done when:** a web image of the web app runs with this repository's Compose file and Caddyfile in the local trial (`deploy/README.md`, "Trying the stack locally").

**Touches:** D-096 point 1.

### Bring up production

**What.** On the VM: the Compose stack of `deploy/docker-compose.prod.yml` with images built for x86_64 (`build-images.sh --push`, never tried), `migrate` and then `seed` from the knowledge bucket (the first real `publish` and the first `seed` from a bucket were tested only against a stand-in), read access to the knowledge bucket for the VM's service account, the public bucket without a lifecycle rule (D-104 point 8), nightly backups, and the DNS record for `gbp.heyponi.com`. Then, on each real database once it is migrated: connect the GBP managing account and the sending mailbox in the dashboard.

**Done when:** the dashboard is served at its address with a real certificate, the status page is green (knowledge base, GBP token, discovery, Pub/Sub), a backup is written and restored once, and staff sign in from a phone.

**Touches:** D-078 (seed only), D-079 (connect in the dashboard), D-085 (buckets), D-087 (no mock in any image or Compose file).

### What only a deployment can prove

**What.** Things tried only locally or against stand-ins: a real Let's Encrypt certificate; the dashboard under the Content-Security-Policy in a browser, where it frames a report's page from the public bucket and another bucket's object is blocked; Pub/Sub and the metadata server from a container on the VM; the Cloud Storage upload, a public read without listing, the move of a report's page to `a/` (D-104) and the service account's role, with what the code takes from Google's documentation without a trial: that the archive keeps the page's `Cache-Control: no-store`, that a copy inside the bucket always finishes in one call (`done: true`), that Cloud Storage takes the copy's POST without a body (`Content-Length: 0`), and what the bucket's soft-delete policy keeps of a deleted original; a post with a video sent by the engine itself (needs the public bucket); sign-in from a phone with a real account; a push that reaches a TestFlight build with the production APNs key (D-097; before that, if not seen yet, one that reaches a build run from Xcode against a local engine with the sandbox key).

**Done when:** each is seen working once.

### Watching the running system

**What.** Nothing watches the VM from outside (`GET /api/health` is there for an uptime check), logs stay in Docker's local files (the Ops Agent can forward them), and a failed backup is only logged; the notifications could raise it as a system problem.

**Done when:** an outage, a failed backup and the engine's logs reach someone without logging in to the VM.

## Going live with the MVP clients

The owner's steps, in this order, once the system is deployed. The engine switches nothing on by itself: a location (`enabled`, D-102), the posting switches, email sending, auto reply and "send automatically" are a person's (`CLAUDE.md`, rules that protect clients).

### The first real reply, and a week of replies through the system

**What.** The owner posts the first real reply through the dashboard on a review they choose and sees it confirmed as published. Then staff answer every new review of the three MVP locations through the dashboard for a week. Regenerating with instructions has never been tried against the real model.

**Done when:** a week of replies went out through the dashboard and none was posted twice.

**Touches:** D-062, D-063.

### Email notifications on

**What.** Connect `gbp@heyponi.com` on the production database, add rules and switch email sending on. Then measure the time from a review's sync to the escalation email in the inbox (target: 5 minutes; the alert is written in the same run as the analysis).

**Done when:** a real escalation email arrived and its delay is known.

**Touches:** D-066; no real email from tests or scripts.

### Go-live tests and the auto reply rollout

**What.** Before anything auto replies: the judge's provider in the engine's environment (`PONI_LLM_ANTHROPIC_BASE_URL`, `_API_KEY`, `_PROTOCOL=anthropic`; the judge has never been called from this code); the owner's rating of the 58 replies of the spike, compared with the judge's; a first real go-live test of each MVP location, started by the owner, which also shows what a test spent and how long it took. Then a go-ahead per location: Gangnam AYCE Buffet 5★ first, then all three locations, then 4★, and two weeks of watching. Two known costs are accepted until then and stay open: nothing checks the Chinese script of a reply (D-056), and an offer or a promise in a reply is noticed only by the model (D-058).

**Done when:** two weeks of auto reply with no incident, and the typical reply time for 4 and 5★ reviews is under an hour.

**Touches:** D-069 to D-074; a test is started only by a person; code never switches auto reply on or lifts a pause.

### The first real reports

**What.** The owner approves the report layout. The first report built with the models on shows what the summary says and costs (one call per report; it has never been asked for). The first reports are sent once sending is on and each location has a schedule with recipients.

**Done when:** a monthly report of each MVP location was sent to its recipients.

**Touches:** D-085; a report is sent only by a person or a schedule a person set to send.

### The first real local posts

**What.** A post for each MVP location drafted, approved and published through the dashboard; a scheduled one removed again; ideas and texts from the model used on a real location.

The first edits of a post at Google (D-099) are made on X Vision Media's own profile and watched, one of a live post and one of a scheduled post that is not published yet, because the edit was built without a trial. Three things nobody knows until then: which of the six fields Google takes in `updateMask` (try each: the text, the button, an event's title and dates, an offer's parts, another photo, the language); whether an edit sends a live post back to `PROCESSING` or can get it `REJECTED`; and whether a scheduled post can be edited at all. A field Google refuses comes back as a draft edit with Google's message and leaves the post as it was. What is found is written into D-099, and a field Google never takes is taken out of the mask. The same edits confirm what the code takes from Google's documentation without proof: that a 400, 403 or 404 to the PATCH means nothing was changed; that a field named in the mask replaces that field whole, and one named and left out of the body is cleared; that the PATCH answers with the post as it then is, under the same name; that a field outside the mask is left alone; and that a read of one post says what the location's list says about it.

Several photos and videos on one post (D-101) follow what Google's own interface takes, untried through the API. Also on X Vision Media's own profile: a post with two photos, one with a photo and a video, one with ten files, and an edit that puts a post's files in another order; see what Google accepts, whether it keeps the order, and what the post shows. A number or mix Google refuses comes back as a draft with Google's message. What is found is written into D-101, and `domain::kLocalPostMediaMax` follows it. The same new posts show whether Google gives a post's items new names when its processing finishes (D-114 point 4); if it does, an edit saved while the post was processing stops once and saving it again resolves it, never a wrong send.

**Done when:** all three are done on the production system, the two edits were made, the posts with several files were sent, and what they showed is written down.

**Touches:** D-088, D-094, D-099, D-101.

### Questions for the owner

- **A US-region DashScope key.** The local key is a cn-beijing workspace; D-059 point 1 makes the US region the primary.
- **The 5-minute target for new reviews.** Google's API returns a new review about 5 minutes after it is written (once after 95 minutes) and notifies after 10 to 16 minutes. Suggested: count the target from the moment Google's API returns the review, which the 2-minute poll meets.
- **Outbound POSTs to Google's other hosts.** Whether the outbound client should limit POSTs to the engine's known addresses on every Google host (OAuth token, Pub/Sub, Gmail, Cloud Storage), not only on `mybusiness.googleapis.com`. Today that is a rule for the calling code (`CLAUDE.md`, the four changes to a profile).

## After the MVP

In the suggested order.

### Move to a PONI organization account for GBP access

**What and why.** The personal Gmail is the GBP managing account (D-009), and one account holds all client access. Every client has to re-invite the new account, so it is done once, before more clients are onboarded.

**Done when:** every MVP location is managed through the organization account and the engine is connected to it.

**Touches:** D-009, D-100 point 5, D-079.

### Onboard the other clients

**What.** The other 50 to 100 locations, in batches. A client of a new business type needs a complete industry pack first: profile, test corpus with the cases the complete-pack rule asks for, a made-up business, and a live run of the suite (FR-13). Each location is then switched on, given its industry, and needs its content settings and reply settings reviewed and a go-live test before it auto replies.

**Done when:** each batch is switched on, has settings, and runs through the approval queue.

**Touches:** D-078, D-107; `knowledge/README.md`; an industry is supported only with a complete pack.

### Profile accuracy (FR-9)

**What.** Reference records per location, alerts when Google changes a profile, a daily comparison, website scans and holiday reminders. Alert only: the engine never edits a profile (D-016 point 1). Nothing of it is built.

**Touches:** D-016 point 1; the four changes to a profile in `CLAUDE.md` stay four.

### Cases (FR-12)

**What.** Tracked follow-up on negative reviews (statuses Open, Investigating, Responded, Closed, the "communicating with customer" flag, rules over the analyzer's output), built on the escalations, which are already the simplest form of a case.

**Touches:** D-054.

### More notification channels, and staff tied to locations

**What.** As the need appears: channels beyond email and push (D-097), and staff who see only the locations they are assigned while admins see every location (D-127 point 9). The authorization hook already gives each request `visible_locations`, which only the audit log reads today.

### Clean-up of old reports, posts and uploads

**What.** A script outside the engine, run by hand or by the VM's cron once in a while, that replaces Cloud Storage's lifecycle rule (D-104 point 8). It works from the database's records, not from the bucket: it expires every report built more than the retention period ago (by `reports.built_at`, a period to be chosen) by discard's steps (`discarding`, the copy to `a/`, the delete of the original) with `expired` at the end; it marks old `draft` and `rejected` local posts `expired` (a new status of a post; nothing that was ever sent is touched, D-094 point 2) and deletes their uploads, but only an upload that no open post or edit names in its `content`, `approved_content` or `base_content`, because copies and edits share uploads (D-101 point 3); and it lists the bucket with credentials of its own and deletes an object no row names once it is a day old (an upload is written before its row). It takes the same row locks as the engine, never touches a report that is `building` or `discarding`, and writes audit entries as `system:cleanup`. The archive (`a/`) is kept for good. `kMediaUsableFor` in `db/repo_local_posts.cpp` (360 days, and its message that the file "may be gone") follows the period the script deletes uploads after.

**Touches:** D-085, D-094, D-101, D-104; `deploy/README.md` (how and when it runs, and the role that may list and delete).

### Report pages rendered outside the engine

**What.** Render the report page from the stored JSON outside the C++ engine.

**Touches:** D-085; the report page's rules (`html_escape`, no script) in `CLAUDE.md`.

## CI in this repository

### The live suite's secrets

**What.** `ai-live.yml` reads `PONI_LLM_DASHSCOPE_BASE_URL` and `PONI_LLM_DASHSCOPE_API_KEY` as repository secrets, which are not set yet.

**Done when:** the manually started AI live suite runs.
