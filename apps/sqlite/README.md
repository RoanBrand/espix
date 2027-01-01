# SQLite

SQLite 3.55.0 and its shell, `sqlite3`: upstream's amalgamation, unchanged, built
with `tools/espix-cc` as an ordinary POSIX app on either chip. `sudo pkg install sqlite`
on a board installs it. It is never put in the rootfs image, and built only when named:

    ./tools/build-apps.sh sqlite                 # for the active target
    scp apps/sqlite/build-esp32s31/sqlite.staged esp@<board>:sqlite3

then, on the board, `sudo mv sqlite3 /bin/`.

    sqlite3 my.db "create table t(a, b)" "insert into t values(1, 'one')"
    sqlite3 my.db < script.sql

- **Several processes may use one database.** A second writer is told `database is
  locked`, or waits with `.timeout MS`; readers go on meanwhile. The locks are
  `fcntl()`'s ([POSIX.md](../../docs/POSIX.md)).
- **A transaction is whole or not there**, through a `kill -9` too: the next to
  open the database rolls the journal back.
- **`pragma journal_mode=wal` works**, between processes too: a writer never keeps a
  reader waiting. With `pragma synchronous=normal` a commit then waits for no sync: a
  small one takes 30 ms on a USB stick's ext4.
- **Keep a database that is written often on a USB stick**, not on the internal
  flash: each commit there erases several blocks of it, and takes about 100 ms.
- **Memory**: 830 KB of program, which the S3 loads again for each copy that runs,
  so about three at once there; the S31 shares it. Sorting and temporary tables are
  in PSRAM, not on flash.

What it needed from espix: `fcntl()` locks, mappings of a file that processes share,
`getrusage()`, and `prog < file` from espix's own shell.
