# Web interface: templates, escaping and languages

The template web UI (`data/config/eMule.tmpl`, rendered by `src/core/webserver/WebServer.cpp`)
and how its text is filled in, escaped and translated. The REST API under `/api/v1` is not
covered here; it stays English and returns JSON.

## Template syntax

- **Sections:** `<--TMPL_NAME-->` … `<--TMPL_NAME_END-->`. Each page builder fills one or
  more sections.
- **Variables:** `[Key]` becomes a value the builder supplies.
- **Translatable text:**
  - `{{Text}}` is element text or a quoted attribute value.
  - `{{js:Text}}` sits inside a `'…'` / `"…"` JavaScript string literal.
- **Custom templates** (`webserver.templatePath`) without markers still render, in English.

## Where the files come from

- **Template:** `webserver.templatePath`, else `Config/eMule.tmpl` (seeded, tracks the build
  unless edited), else the program folder's bundled `config/eMule.tmpl`.
- **Images, styles, scripts** (`.css .js .png .gif .jpg .ico`), per file, first found:
  1. the folder of a custom `templatePath`;
  2. `Config/webserver/` — the user's overrides, empty by default but for a `README.txt`;
  3. the program folder's bundled `config/webserver/` (`AppConfig::bundledDataDir()`).
- `Config/webserver/` is no longer seeded (#88). Copies an older version seeded there are removed
  on start unless edited; an edited one stays and acts as an override.
- Windows portable mode: the config dir is the bundle; its `webserver/` is the shipped folder.

## How substitution works

`WebTemplateEngine::substitute()` makes **one left-to-right pass**:

- **`[Key]`:** replaced by its value.
  - A key the builder did not supply stays as written, so CSS `input[type=…]`, `[hidden]`
    and script `a[i]` are safe.
  - Inserted values are never scanned again. A file or server named `[Session]` stays
    exactly that.
  - The old engine ran `replace()` once per key, which rewrote such names.
- **`{{Text}}`:** `QCoreApplication::translate("eMule::WebServer", "Text")`, then HTML-escaped.
- **`{{js:Text}}`:** the same translation, escaped for a JS string literal.
  - `\ ' " < > &` become `\x..` escapes, and line breaks become `\n` / ` `.
  - The result holds no HTML-special character, so it is safe in a `<script>` block and in
    an `on*` attribute alike.
  - Script that puts such text into `innerHTML` must still pass it through `esc()`.
    The header defines `esc()`; the menu helpers `mi()` and `unMi()` already call it.

## Marker rules

- **Content:** plain text on one line, with no `<`, `&`, `{` or `}`. Use `…` rather than `&hellip;`.
- **Values stay outside:** write `{{Downloads}} ([DownloadCount])`.
- **Script placeholders:** a sentence the page script completes uses `%1`, `%2`, filled by
  `unFmt()`. A JS string cannot pick a plural form, so it says "download(s)".
- **Reuse:** where the Qt GUI already has the same sentence, copy its English wording exactly.
  `translate_missing.py reuse` then fills in its translation.

## Escaping rules for page builders

- **Every value that is not markup the builder produced itself goes through `htmlText()`.**
  That includes server names and descriptions, log lines, the nickname, file names, release
  names and categories. The engine does no escaping of its own.
- **Remote-controlled values never go inside a JS string in an attribute.** They go into a
  `data-*` attribute that the script reads with `this.dataset`.
  - Examples: `servermenu(event,'[Session]',this.dataset.ip,this.dataset.port)`,
    `sharedmenu(event,this.dataset.link)`, and every Usenet row.
- **Translated sentences that contain markup:** escape the translation, then add the markup
  as arguments. Use the multi-argument form so an argument holding `%2` stays text:
  `htmlText(tr("… %1 …")).arg(strong(name), htmlText(other))`.
- **Numbers in `arg()`:** pass them as `QString::number(…)` to the multi-argument call.
  Chained `.arg().arg()` would reinterpret a `%2` inside the first argument.

## Languages

- **Default:** the app language, `general.language` in `preferences.yml`. Empty means the
  system locale, the same rule the GUI uses.
- **Override:**
  - The header's language menu sets it for one session by loading the page with
    `?setlang=<code>`.
  - An empty code follows the app again, and an unknown code is ignored.
  - The choice lives with the session and ends with it.
- **Incoming listing and player** (`/api/v1/incoming`, token routes with no session):
  - They honour a `lang=` parameter, and every link they draw carries it on.
  - The Usenet page adds it to the links it opens.
- **Translated:** every page and fragment, and the web UI's own JSON routes
  (`/usenet/action`, `/usenet/add`, `/usenet/entries`).
- **English:** the REST API.
- **Languages offered:** exactly the `emuleqt_<code>.qm` files the GUI ships
  (`AppConfig::availableLanguages()`), plus English.

### Mechanism

- **The router:** `TranslationRouter` (`src/core/app/TranslationRouter.{h,cpp}`) is a
  `QTranslator` that `emulecored` installs once.
- **Outside a scope** it translates nothing. The log, IPC, the REST API and worker threads
  behave exactly as if no translator were installed.
- **Inside a scope:** a web-UI handler opens `TranslationRouter::Scope(router, code)`, and
  every translation lookup on that thread then answers in `code`. That covers `tr()` and
  core helpers such as `formatByteSize` units and rating labels.
- **Loading:** translators load on first use through `AppConfig::langCandidates()` and are
  kept for the life of the process.
- **Context:** template markers and the web server's C++ strings share `eMule::WebServer`.
  Member functions call `tr()`; anonymous-namespace helpers call `WebServer::tr()`.

## Adding or changing a string

1. **Mark it.**
   - In the template, wrap it in `{{…}}` or `{{js:…}}`.
   - In C++, use `tr()` or `WebServer::tr()`. Never use a local `tr` lambda, which lupdate
     files under the wrong context.
2. **Extract:** run `scripts/localize.sh extract`.
   - It runs `scripts/extract_web_strings.py` first, which regenerates
     `src/core/webserver/WebTemplateStrings.h` so lupdate sees the markers.
   - lupdate runs with `-I src/core`, so `tr()` in `WebServer.cpp` lands in
     `eMule::WebServer` rather than `WebServer`.
3. **Borrow existing translations:** `scripts/translate_missing.py reuse` copies them from
   identical source text in other contexts.
4. **Translate the rest:**
   - `scripts/translate_missing.py export --context eMule::WebServer`
   - fill in `lang/missing.json`
   - `scripts/translate_missing.py apply`
5. **Tidy and build:**
   - Run `scripts/localize.sh extract` again, because `reuse` and `apply` rewrite the `.ts`
     layout.
   - Build: `qt_add_translations` compiles the `.qm`.

`tst_WebServer` fails in three cases:

- `WebTemplateStrings.h` is stale.
- A marker contains markup.
- The shipped German catalogue does not translate the web context.

## Pages and features beyond MFC (template version 14)

- **Live updates.** Elements marked `data-live="name"` are fetched again every 3 s
  (same URL, plus `st=<stream token>`) and swapped by name. Ticked boxes, scroll
  positions and `data-stick-end` (log, chat) survive. No poll while the tab is
  hidden, a menu is open, a drag is on, or the user types inside a live part.
  - `st=` makes `mintPageStreamToken` reuse the page's token while it is valid
    for that session, so a playing preview keeps its link.
  - The header polls `GET /ui/status` (session only) every 5 s: speeds, limits,
    server, `chatIn`, and `done`/`failed` `[key, name]` lists of every network.
- **Player page** (section `PLAYER`, `sendPlayerPage`). Preview links of video and audio carry
  `player=<name>`; a browser opening one gets this page, everything else the stream. A template
  without the section serves the stream as before.
- **Actions without reload.** `<form class="ajax">` and `ajaxPost()` POST to `/`
  with `ret=<page>`; the redirect target is swapped in like a poll. `ret` must
  match `^[a-z0-9]+(&[a-z]+=[0-9A-Za-z]{0,64})?$`, otherwise the old redirect.
  - One-shot notices: `m_webUiNotice` → `[UiNotice]` (`#ui-notice`). An ajax
    answer shows it, and any `[data-notice] p`, as a toast.
- **Filters.** Every `table[data-filter=key]` gets a text box and a status menu
  built from the rows' `data-status` / `data-status-text`. Values are kept per tab
  (sessionStorage).
- **Trees** (Hoster packages, torrent files). `tr[data-group=id]` holds the `tr[data-in=id]` rows
  after it; they start collapsed, open ids are kept per tab (`tree:<key>`). Filter, sort and pages
  work on the top rows; a hoster package shows while one of its items passes the filter, and its tick
  box is its items'. Package rows have class `tree-head` (`HOSTER_PACKAGE_LINE`).
  - Torrent files are fetched only while open: the poll adds `open=<id>` per expanded torrent (max. 100).
- **No peer IP addresses** in the lists (Kad and ed3k nodes, clients, sources) or Client
  Details; only Torrents and the server list show them. The REST API still returns them.
- **Bulk actions.** Transfer rows tick `name="file"`; the transfer ops take
  several `file=` values (eD2K hash or ed3k root), plus `op=category&cat=N`.
  Torrents and Hoster tick `ids`.
- **Add anywhere.** Drop files or links on any page, or paste links (asks
  first). `POST w=add` routes each one:
  - `ed2k://` → download queue, `ed3k:` → ed3k, `magnet:` → BitTorrent;
  - `http(s)` → Usenet when the path ends in `.nzb`, else Hoster;
  - files: `.torrent`, `.nzb`, `.dlc/.rsdf/.ccf`, `.emulecollection` (each
    entry queued like a search result).
- **Category picker** (`CATEGORY_PICKER`, `categoryPicker()` / `pickedCategory()`): the
  Add Link and Usenet add forms and the search results' Download. Fields marked
  `data-keep` keep their value when a live part is swapped.
- **Add options** (report #93): `cat=N` files eD2K/ed3k/Usenet/collection adds in
  category N; `cat=-1&newcat=Name` reuses that name or creates it (`qbitCategoryIndex`);
  `package=` names the hoster package. Torrents take no category. Drop and paste send
  none: added at once, uncategorised (auto-categorisation still runs). `ed2k=` on any
  page takes `cat` too (MFC WEB_ADDDOWNLOADS).
- **Add Link page** (`?w=addlink&link=`): only shows, the form adds. The manifest
  and "Open magnet links here" register it as the `magnet:` handler. Without a
  session the login form carries `next=addlink&link=…` (the SameSite cookie is not
  sent on that hop); `next` is accepted only in that shape.
- **ed3k downloads** are rows of the Transfer list, as in the Qt GUI (`ed3kTransferLines()`,
  64-hex roots only), told apart by the Network column. Stop pauses them; they have no
  automatic priority.
- **ed3k page** (`w=ed3k`): node status (`Ed3kWebBackend::status()`) and, for admins, the
  Kad nodes (`ed3k.nodes`). The nav tab is hidden while ed3k is off.
- **Hoster priority** (`w=hoster&op=priority&prio=-3..3`): ticked items get their own; a fully ticked
  package (`pkgs=<id>`, its `tree-check` box) gets the package's instead. *Priority* column shows them.
- **Hoster proxy** (`w=hoster`): Enable / Disable Credit Proxy Download on ticked rows (a link that may
  carry a login is refused without `allowprivate=1`, set by the page after it asked), "Not verified" /
  "Via credit proxy" mark, `&id=N` lists the proxies of one item, and the proxy cache with seeding and remove.
- **Messages page** (`w=messages&peer=HASH`): friends plus anyone in the chat log.
  The log is a 500-line ring in `WebServer` (`noteChatMessage`), fed by the daemon
  for received messages and for messages the GUI sends. Sending uses
  `ops::sendChatMessage`, the one IPC `SendChatMessage` uses. Add/remove friends.
- **Scheduler page** (`w=scheduler`): list, master switch, enable/remove per
  rule, add a rule with one action. Changes stop, save and re-check the scheduler
  like IPC `SaveSchedules`.
- **Remote GUI** (toolbar, admins only): a dialog like Options › General › Core › *Create Connect
  Script...*. Address = the host the page was opened by (empty for localhost), port = `ipc.port`,
  system = the browser's.
  - `GET /remotegui/script?os=&host=&port=` (admin session) answers `{name, script}` from
    `CoreConnectScript`, the GUI dialog's generator, always without a token.
  - The REST API never exposes the IPC token. The user types it in; the page puts it into the script in
    the browser, so it is never sent. Empty: the script asks for it.
  - Both button and dialog live in the template's `HEADER`: a custom or old MFC template has neither.
- **Speed menu** (header "Limits"): presets of the line capacity
  (`maxGraph*Rate`), own values, alternative speed. `POST w=speed` goes through
  `ApiBackend::applyPreferences`.
- **Themes.** `html[data-theme]` = `classic` (the rules), `dark` or `light`
  (overrides at the end of the stylesheet). Auto follows `prefers-color-scheme`.
  The choice is kept per browser (localStorage).
- **Phones.** Viewport meta, `@media (max-width: 760px)`: scrolling nav, columns
  marked `opt` hidden, tables scroll inside their live part, 16 px inputs, long
  press opens row menus.
- **App and notifications.** `GET /manifest.webmanifest` (no session needed) with
  `app-icon-*.png`. Browser notifications for finished/failed downloads and new
  messages need HTTPS or localhost; in-page toasts always show. The first poll of a
  tab only learns what is already finished.

## webui.js and the page bridge

`data/config/webserver/webui.js` (loaded by the footer, admins and guests) adds what the server does
not render: details dialogs, sorting, columns, paging, search tabs, the Clients page, the settings
tabs, the statistics tree and the graphs with history. Without it every page still works in its
server-rendered form. It is tied to this template; custom and MFC templates do not load it and stay
as they were.

- `POST /ui/api {"op", "args"}`: runs one REST operation on the **login cookie**. Same origin only,
  JSON only, 256 KiB. `kBridgeOps` in `WebServerBridge.cpp` is the allow list; anything else is 404.
  Guests reach only the rows marked so there. No API key is involved, and the REST API does not
  accept the cookie in return.
- `GET /ui/strings.js`: the script's texts in the page's language.
- `GET /ui/events?topics=`: the REST event stream on an admin's cookie; ends with the session. The
  3 s poll stays, events only make it react sooner.
- Texts: `T('English')` with a literal. `extract_web_strings.py` collects them into
  `kWebScriptStrings`; a test fails when that list is stale.
- Lists: give a formatted cell its number in `data-v`, and the row a `data-cat`/`data-hash`.
- Descriptions on the Preferences page come from the REST schema and are English.

Admin logins can therefore change everything `preferences.patch` takes, shared folders, and category
folders. The REST key could do that before; the web login could not.

## Sign-in from qDonkey

The phone app's Web UI button asks over IPC (`GetWebAccess`, already behind the IPC token) and gets the port,
the core's addresses and a ticket: id + secret, kept in memory, valid 2 min, at most 8.

- `GET /ui/hello?id=&n=`: HMAC-SHA256(secret, "emuleqt-web" + nonce) in hex, 404 for an unknown id. The app
  learns that the port is reachable and that it is its core before it sends the secret.
- `GET /?ticket=<id>.<secret>`: an admin session, once; a wrong secret ends the ticket too. The answer is a page
  that goes on to `?w=transfer`, not a redirect: coming from another app, a browser would not send
  the `SameSite=Strict` cookie along.
- Listen address 127.0.0.1: no addresses are given, the app then says what to change.

## Behind a reverse proxy

Every URL in the pages is relative, so the server may sit under a folder (`https://nas/emule/`,
**with** the trailing slash). The proxy has to strip the folder and to pass `X-Forwarded-Host`;
otherwise the same-origin check refuses every change. nginx: `proxy_buffering off` for `ui/events`.
