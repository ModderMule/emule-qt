# Automation: run a program when a download completes

Options: *Advanced options › Automation*. Off by default. Idea and placeholders from qBittorrent, its
scripts work unchanged.

One command for all networks, a check box per network (eD2K, ed3k, BitTorrent, Usenet, hoster). A
script that needs to tell them apart gets the network as `%P`.

Code: `utils/CompletionCommand.{h,cpp}` (placeholders, start), `src/daemon/CompletionRunner.{h,cpp}`
(what counts as complete per network), `src/gui/dialogs/AutomationPage.{h,cpp}`. Tests:
`tst_CompletionCommand`.

| Placeholder | Value |
| --- | --- |
| `%N` | name |
| `%P` | network: `ed2k`, `ed3k`, `bittorrent`, `usenet`, `hoster` |
| `%L` | category, empty for none; a title used twice reads `Movies (2)`, as in the GUI |
| `%F` | path of the file, or of the folder if there are several |
| `%R` | path of the folder if there are several files, else empty |
| `%D` | folder it was saved to |
| `%C` | number of files |
| `%Z` | size in bytes |
| `%K` | ID: MD4, ed3k root, torrent ID, queue ID |
| `%T` | BitTorrent: current tracker (may hold a passkey); hoster: host |
| `%I`, `%J` | BitTorrent: info hash v1, v2; `-` if there is none |
| `%M` | BitTorrent: comment |
| `%%` | a percent sign |

Example: `/home/me/done.sh "%P" "%L" "%N" "%F"`

## When it runs

- eD2K, ed3k: per file, once moved to incoming. An ed3k folder runs it per file.
- BitTorrent: per torrent, all wanted files on disk. Not for a seed that was added or checked.
- Usenet: per release, after repair and unpacking, successful ones only.
- Hoster: per file; an archive once for all its volumes, after it is unpacked. An archive that fails
  to unpack does not run it.
- A download joined by other networks runs it once, for the network it was added in.

## Safety

- Runs on the core's computer with the core's rights, detached; its output is dropped, the log says
  whether it started.
- No shell. The command line is split first, then the placeholders are filled in: a name cannot add
  arguments. For shell syntax put it in a script.
- Windows batch files are run by `cmd.exe`: in values `"` becomes `'` and `%` becomes `_`, arguments
  with special characters are quoted.
- Names come from strangers: quote `"$1"` in your script too.
- Shown but not settable over REST/MCP, like every setting that runs a program.

Settings (`automation:` in preferences.yml): `completionCommandEnabled`, `completionCommand`,
`completionCommandNetworks` (1 eD2K + 2 ed3k + 4 BitTorrent + 8 Usenet + 16 hoster).
