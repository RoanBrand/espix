# SQLite

SQLite 3.55.0 and its shell, `sqlite3`: upstream's amalgamation, unchanged, built
with `tools/espix-cc` as an ordinary POSIX app on either chip. Optional: built only
when named, and never put in the rootfs image.

    ./tools/build-apps.sh sqlite                 # for the active target
    scp apps/sqlite/build-esp32s31/sqlite.staged esp@<board>:/tmp/sqlite3

then, on the board, `sudo cp /tmp/sqlite3 /bin/` and `chmod 755` it.

    sqlite3 my.db "create table t(a, b)" "insert into t values(1, 'one')"
    sqlite3 my.db < script.sql

- **Several processes may use one database.** A second writer is told `database is
  locked`, or waits with `.timeout MS`; readers go on meanwhile. The locks are
  `fcntl()`'s ([POSIX.md](../../docs/POSIX.md)).
- **A transaction is whole or not there**, through a `kill -9` too: the next to
  open the database rolls the journal back.
- **No write-ahead log** (`pragma journal_mode=wal` stays `delete`). Its processes
  share an index through `mmap()`, and espix gives each its own copy of the page.
- **Memory**: 830 KB of program, which the S3 loads again for each copy that runs,
  so about three at once there; the S31 shares it. Sorting and temporary tables are
  in PSRAM, not on flash.

What it needed from espix: `fcntl()` locks, `getrusage()`, and `prog < file` from
espix's own shell.
