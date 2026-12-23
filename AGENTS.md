<!-- Generated from .claude/CLAUDE.md by scripts/sync-agents.local.py. Edit the source, not this file. -->

# Project Instructions

## C++ Coding Standards

- write .md files into a subfolder ./docs/
- never remove ToDo comments unless fully implemented
- write private functions at the end of the file after public functions
- use inheritance to avoid duplicate code. When adding similar features in a 2nd file, check if refactoring to a parent class makes sense
- write modern `C++23` code according to latest standard
- Use the latest Qt version 6 installed at `/Users/daniel/Qt`
- use the app Log class instead of `qDebug`
- don't use `git commit` and `git add` unless explicitly instructed
- keep code comments concise and short. Relax on grammar.
- when adding new sources: add them to `CMakeLists.txt` and `.vcxproj` files
- Linux CI builds with GCC 12 (Ubuntu 22.04): avoid C++23 library features it lacks (`std::ranges::contains`, `ranges::to`, `ranges::fold_*`, `views::zip/enumerate/chunk`, `std::print`, `flat_map`); use `std::ranges::find` etc. instead


## GUI
- make the GUI look as close to the original MFC GUI as possible by comparing with screenshots at `docs/eMuleScreensGUI`
- no need for backwards compatibility between GUI and core. Latest GUI working with latest core is preferred
- always localize translations using `./scripts/translate_missing.py`


## eMule protocol
- when assigning new Opcodes, check `/Users/daniel/Documents/Coding/CPP/eMulev0.50a.-MorphXTv12.7/srchybrid/opcodes.h` for unused opcodes under the same prefix `OP_/ST_/FT_/...`


## ed3k
- for file hosting & decrypt crawler implementations, compare with JDownloader at `/Volumes/MySSD/Coding/Java/JDownloader` and `/Volumes/MySSD/Coding/Java/JDBrowser`
- when writing protocol spec: be token efficient and relax on grammar
- don't implement `chaintube`, `mail` and `market` extension in eMuleQt. These belong in other repos

## Testing
- open ports: TCP + UDP `5662` for ed2k, `6588` for BitTorrent
- kill `emulecored` after testing
- never disable UDP or TCP encryption as it is required by most peers to connect
- start the GUI with  `--screenshot` cmd arg to take screenshots
- local config for debugging is at `$HOME/eMuleQt/Config/preferences.yml`
- use LLDB to fix crashes via stack trace: `lldb -o "settings set auto-confirm true" -o "process launch -- download_askedForAnotherFile download_completesLargeFileNoMultiPacket" -k "bt" -k "quit" -- ./tests/tst_TcpConnect 2>&1`

## Building
- always run builds and tests in the background so other work can continue meanwhile