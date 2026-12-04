# NetBoX - User application (C++17)

User application for NetBoX, Phase III (final version). All the commands and
messages of the statement are implemented. This file explains how the program is
organized, how each limit and requirement of the statement was handled, and the
decisions taken where the statement leaves the choice open.

## 1. Build and run

```sh
make
./user -m 58001                  # course DS: 193.136.138.142, port 59000 (defaults)
./user -m 58001 -n 192.168.1.1   # inside lab LT5
```

Files are published from, and downloaded to, the current directory.

## 2. Organization

```text
src/app/user.cpp           main(), keyboard loop, command dispatch
src/commands/commands.cpp  the commands and their DS messages; background get
src/network/network.cpp    sockets, complete reads and writes, timeouts
src/peer/peer.cpp          peer server (answers GET) and download client
src/protocol/protocol.cpp  validation of the fields of section 4.4; reply checks
src/console/console.cpp    terminal output shared with the download threads
```

The program uses blocking sockets and threads:

- **Main thread**: reads and runs one command at a time.
- **Peer server**: one thread waits in `accept()` on the `-m` port for the whole run,
  and each incoming connection is served by its own thread (at most 10).
- **Downloads**: each `get` runs in its own thread (at most 8), with its own UDP
  socket.

Two small helpers support this design:

- **Console module** (console.cpp). All messages are printed with `say()` and
  `say_error()` instead of `printf()`. A download thread calls `capture_messages()`,
  so its messages go to a string instead of the terminal; when it ends,
  `console_notify()` shows them all at once. If the interface is waiting at the
  prompt they appear immediately and the prompt is printed again; if a command is
  running they wait until it finishes and appear before the next prompt. A mutex
  protects the terminal, so the output of a download never mixes with the output of
  a command.
- **`ScopedFd` class** (include/scoped_fd.h). It owns a file descriptor and closes it
  in its destructor (RAII). Sockets and files are held in a `ScopedFd`, so every
  return path, including an error in the middle of a transfer, closes them, and no
  descriptor leaks while the program serves many connections. It cannot be copied,
  so a descriptor is never closed twice. Its `close()` also lets the download check
  that the file was written correctly before renaming it.

## 3. Limits and requirements of the statement, and how they were met

**Field limits (4.4).** Checked in protocol.cpp, both on what the user types
(rejected with a message, and nothing is sent) and on the replies of the DS and
peers:
- UID 6 digits, password 8 letters or digits, ports 1 to 65535.
- Filename at most 24 characters, base name of letters, digits, `-` and `_`, a dot
  and a 3-character alphanumeric extension. Since `/` is not allowed, only files of
  the current directory can be published, requested or saved.
- Label 1 to 20 letters, digits, `-` or `_`.
- Fsize 0 to 10,000,000 bytes (at most 8 digits): `publish` refuses a larger file
  before sending `PUB`, the peer server answers `RGT NOK` for one, and the download
  client reads at most 8 digits and rejects a size above the limit.
- `RLS` at most 50 filenames: a reply with more is rejected as malformed.

**Check that the file exists before `PUB` (4.1 g).** It must exist in the current
directory, be a regular file (not a directory or a symbolic link) and respect the
size limit; otherwise a message is shown and no `PUB` is sent. The `Fsize` sent is
the real size of the file.

**`exit` while logged in (3.1).** Refused with `Please execute logout before exit.`

**UDP client, TCP server and client, and user interface at the same time (2.1).**
Solved with the threads of section 2: a download does not block the prompt, and the
peer server answers other users while this user types or waits for the DS.

**"Only one messaging command can be issued at a given time" (3.1).** Commands are
read and executed one at a time, and the DS messages of each command are sequential
(request, reply, next request). Only `get` continues in the background (decision 2
below), with its own UDP socket, so DS replies never reach the wrong thread.

**`WHR` "rechecks availability after version selection" (4.1 n).** `get` sends
`VRS`, chooses a version, sends `WHR` for that UID, and only then connects to the IP
address and port returned and sends `GET`.

**Result of `get`: success, filename, size and where it was stored (3.1, 4.3).**
For example `Download of video.mp4 completed successfully: 13 bytes from UID 555555
(label 1080p, published ...).` followed by `Saved as ./video.mp4`, or the reason for
the failure.

**"The TCP connection is closed by the requesting side" (4.3).** The download client
closes the connection after reading the reply. The peer server, after replying, only
calls `shutdown(SHUT_WR)` and waits for the client to close (discarding at most 64 KB,
and giving up after 30 seconds without data). If it closed first while bytes from
the client were still unread, the kernel would send a reset (RST), which can destroy
the reply before the client reads it.

**Unexpected message gives `ERR`; wrong syntax gives status `ERR` (4.1, 4.3).** The
peer server answers:
- `ERR\n` to anything that is not a `GET` line (also a line with no `\n` in its first
  64 characters; a valid request has at most 29);
- `RGT ERR\n` to a `GET` with the wrong number of fields or an invalid filename;
- `RGT NOK\n` if there is no such file;
- `RGT OK Fsize Fdata\n` otherwise: one space between items and a final `\n`, as the
  general message rules require.

**`read()`/`write()` may transfer fewer bytes than asked (5.3).** All TCP input and
output goes through `write_all` and `read_exact` (network.cpp), which repeat the call
until everything has been transferred. The text of a reply (`RVR`, `RGT OK Fsize`)
is read one byte at a time up to its separator, so the parser never consumes bytes of
the file. Files are copied in blocks of 16 KB and are never held whole in memory.

**No abrupt termination; wrong replies are reported to the user (5.3).** Every DS
reply is checked (prefix, number of fields, status, and the format of each value); a
malformed or unexpected reply, such as a plain `ERR`, is reported and the command
stops. `SIGPIPE` is ignored, so writing to a peer that disconnected returns an error
instead of ending the process. Descriptors are closed on every path (`ScopedFd`,
section 2). Failures of system calls and of thread creation are reported, and
the application keeps running.

## 4. Decisions where the statement leaves the choice open

1. **Threads instead of `select()`.** Section 5.2 lists `select()`, but a transfer of
   up to 10 MB is a long sequence of reads and writes. In its own thread it is a
   simple blocking loop; with one `select()` loop every transfer would need
   non-blocking sockets and a state machine.
2. **`get` in the background.** The prompt returns at once (`Downloading filename in
   the background.`). The result is shown when the download ends: immediately if the
   prompt is waiting, or right after the output of the command that is running, so
   the two never mix (console module, section 2).
3. **Which peer `get` uses.** Online (`AVL`) versions, from the most recent
   publication to the oldest (equal times: smaller UID first). If one fails (peer
   offline, connection refused, `RGT NOK`, wrong size, interrupted transfer), the
   next one is tried.
4. **Extra syntax.** `get filename label` tries only versions with that label (the
   only way to choose between, say, "480p" and "1080p"). `where filename` sends `VRS`
   and one `WHR` per online version, because `WHR` needs a UID, and lists them in the
   order `get` would try them. `help` shows the commands.
5. **Safe saving.** The size sent by the peer must equal the size the DS reported for
   that version. The data goes to `filename.tmp`, which is renamed to `filename` only
   after all bytes arrive and is deleted after a failure. An existing local copy,
   which may be being sent to another peer, is never damaged. Two downloads of the
   same file at the same time are refused.
6. **Simultaneous work.** At most 10 peer connections: one more receives `RGT NOK`
   (the protocol has no "busy" status, and `NOK` makes the requester try another
   peer). At most 8 downloads: another `get` is refused with a message.
7. **Timeouts** (`SO_RCVTIMEO`/`SO_SNDTIMEO`). UDP: 10 seconds without a DS reply,
   with no automatic resend (the user repeats the command). TCP: 30 seconds without
   progress in a read or write, not for the whole transfer, so a slow transfer that
   keeps advancing completes and a stalled one is abandoned.
8. **DS TCP port.** The statement gives only the UDP port; `VRS` uses the same number
   as `-p` (checked with the course DS on port 59000).
9. **Files served.** The peer server serves any regular file with a valid name in its
   current directory, without keeping a list of publications, because publications
   stay in the DS after logout and after the application restarts. Symbolic links
   are refused.
10. **Session.** UID and password are kept in memory after `RLI OK` or `REG`.
    `publish`, `remove`, `logout` and `unregister` without a session are refused
    locally, and the session is cleared when the DS says it is no longer valid (for
    example `NLG` or `UNR`). `list`, `versions`, `where` and `get` need no login.
    `exit` is also refused while downloads are running. If the input ends (Ctrl+D),
    the application waits for the downloads, attempts the logout and exits.
11. **Tolerance with other groups' peers.** The download client also accepts `\n`
    instead of the space after `Fsize`, and does not require the final `\n`. In
    `RVR`, the publication time may contain spaces, so each entry is read up to its
    `AVL` or `NAV`.

## 5. Known limitations

- `RWH` may carry several `IP port` pairs; since `WHR` names one UID, only the first
  is used.
- If the application is killed during a download, `filename.tmp` is left behind; the
  next download of that file replaces it.
- A connection refused by the limit of 10 may see a reset instead of `RGT NOK` if its
  `GET` had not fully arrived yet.
