# Uptown CoD4X native server

This is a **32-bit x86 Windows and Linux executable overlay**, based on the APX
pool-patched CoD4x source at upstream revision
`ddd65fce1a1093017bad2dbb6840d75d11c0d56f`. No libpq is linked into the game.
The authenticated loopback HTTP service owns PostgreSQL/psycopg connections,
authorization, validation, transactions and event-id deduplication.
The native server also owns [Uptown moderation](https://github.com/uptownmodding/deathrun/tree/main/admin).

## Build on Linux

On Debian or Ubuntu amd64, install the 32-bit toolchain and build with the
included source archive.

```bash
sudo apt install build-essential g++-multilib nasm git python3
./build-server.sh --test
```

The Linux executable is `bin/uptown_cod4x_dedrun`. It needs a kernel with
x86 32-bit support and the 32-bit glibc and C++ runtimes. Use `--build-dir`
for the prepared source and objects, `--output-dir` to publish elsewhere,
and `--prepare-only` to inspect the patched source without compiling.
The native PostgreSQL transport and moderation bridge use the same
loopback protocols as Windows. Linux opens its local absolute journal
path exclusively and retains the existing 247-byte record format.
Deploy new Linux binaries through the build script. The stock binary
updater is disabled for the Linux custom build.

Use [the Deathrun Linux launcher](https://github.com/uptownmodding/deathrun#start-a-linux-server)
to run the game with its backend and optional gRPC service.

## Build (PowerShell 5.1 or newer)

```powershell
.\build-server.ps1 -Test
```

The default input is the pinned APX build source archive at
`upstream/apx-cod4x-build-source.zip`. It retains the source needed to build
CoD4X and its bundled dependencies. The archive's SHA256 is
`40ef74fb829cabf0184e964b14f4cf1e34c43a5e0efad62008c7f664f269b2ab`.
Use `-SourceArchive PATH` to select the full local APX source archive with
SHA256 `462df9b1a0880b1e986410bdc6b89483462574c0de74823456ab67dd42395f1f`.
The build extracts and patches a private working copy.

The script extracts its own `build/cod4x-server-src`, verifies every baseline
file, applies the database, chat, inspect and moderation patches in
`patches/`, and copies the native overlay into `src/`.
`src/db_load.cpp` must remain byte-identical to the patched APX baseline:
SHA256 `2ef6fa2f6cea9aa9d3b1c64adc4e6e4501e32d030c9a6ebc87a2dbcbe1415e5d`.
Conflicting private-source edits to the pinned source are rejected.
`-PrepareOnly`
verifies and patches source without downloading or running a compiler.

GCC is portable i686 GCC 8.1.0 POSIX/DWARF, exactly as in the APX build recipe;
NASM is pinned to 3.01. Both archive URLs/checksums are in the script. Downloads,
compiler and logs stay under `.cache` and `logs`; nothing installs
globally. Windows' bundled `tar.exe` extracts GCC. Git is used only for patch
application (no repository/checkout needed). `-Test` additionally requires
Python 3 and builds an isolated native harness. No game process is launched.

Outputs:

- `bin/uptown_cod4x_dedrun.exe` (PE i386)
- `uptown-cod4x-source.zip` (complete corresponding modified source)
- `LICENSE.md` (upstream AGPL-3.0 license)
- `build.json` (revision; baseline, compiler, NASM, binary, bundle,
  patch/build-script and individual source-file SHA256 hashes)

Use `-OutputDirectory .\build\staged-server` to write the executable, source
bundle and build metadata to a separate directory.

Use `-Install -GameRoot "C:\path\to\Call of Duty 4"` to copy the binary to the
game root. A locked destination fails and the running server continues.
The Deathrun wrapper at `tools/build-server.ps1` supplies its game root and keeps
the integrated build workspace in the mod.

The source bundle contains the pinned source with the reviewed patches and
native overlay applied, plus the build recipe and tests under `UPTOWN_BUILD/`. To build directly from an extracted bundle,
put the pinned GCC/NASM on PATH, open `cmd.exe` in its root and run:

```text
mingw32-make -j4 mbedtls tomcrypt SHELL=cmd.exe MAKE=mingw32-make.exe BUILD_NUMBER=0 BUILD_BRANCH=uptown_deathrun BUILD_REVISION=ddd65fce1a1093017bad2dbb6840d75d11c0d56f
mingw32-make -j4 bin/uptown_cod4x_dedrun.exe TARGETNAME=uptown_cod4x_dedrun SHELL=cmd.exe MAKE=mingw32-make.exe BUILD_NUMBER=0 BUILD_BRANCH=uptown_deathrun BUILD_REVISION=ddd65fce1a1093017bad2dbb6840d75d11c0d56f
```

The archive has sorted entries and fixed timestamps. Build inputs are pinned
and recorded; PE/debug paths and linker timestamps mean byte-identical binaries
across different machines/directories are **not** claimed. If distributing the
binary or offering its functionality over a network, comply with the upstream
AGPL and provide the complete corresponding source bundle.

## GSC contract (exactly four new global functions)

Registration is `Uptown_PG_Register()` called from `Scr_AddStockFunctions()`
in `src/scr_vm_main.c`. The makefile explicitly includes the two native C files.

| Global | Result |
| --- | --- |
| `pg_submit(operation, guid, event_id, payload)` | Positive integer handle, or `0` for unavailable/full/invalid configuration, argument types/count or oversized encoded body |
| `pg_status(id)` | `0` queued/running; `1` completed (including any error); `-1` invalid, consumed, cancelled or expired |
| `pg_result(id)` | **GSC array of response-line strings**, consuming a completed result; `[]` for invalid or pending, without consuming pending work |
| `pg_cancel(id)` | `1` if a completed result was discarded, otherwise `0`; never cancels queued/running work |

Submit accepts exactly four string parameters; the other functions accept exactly
one integer. Wrong types/counts do not raise script errors. Poll with a GSC
`wait` between status calls; the native code never waits for I/O on the engine
thread. `pg_result` removes LF/CRLF separators (including the last newline), not
pipe delimiters. A reply line is at most **900 bytes**, a result at most 32 KiB
and 1,024 nonempty lines. Invalid reply syntax becomes a completed `ERR|...`.
No JSON is parsed and no engine database or HTTP globals are used.

Example reply array:

```text
["OK|100|2|0|7", "1=9", "2=10"]
```

`OK|xp|rank|prestige|revision` followed by optional `id=value` lines is the
service contract. Failures are `ERR|code`. Native code checks bounded line
framing and the `OK|`/`ERR|` prefix, leaving operation-specific field semantics
to the service/GSC. Malformed service responses become `ERR|reply_format`.
Other native errors include `transport`, `timeout`, `http_framing`,
`http_headers`, `http_status` and `reply_too_large`.

## Server-only configuration and HTTP service contract

Registered dvars (no ARCHIVE, USERINFO, SERVERINFO, SYSTEMINFO or CONFIG flags):

- `dr_db_host`: default `127.0.0.1`; strict dotted-decimal loopback IPv4 only
  (`127/8`). No DNS, IPv6, octal, abbreviated IPv4, URL syntax or remote hosts.
- `dr_db_port`: default `8766`, range 1–65535.
- `dr_db_token`: empty by default and **required** before submission.
  Provision a random service-matching bearer token privately at startup; do not
  store it in public mod configs or client downloads. No actual secret is
  provided in this repository. Max 512 bytes, RFC 6750 bearer-token characters
  (`A-Z a-z 0-9 - . _ ~ + /`, optional trailing `=`); whitespace/control and
  header-injection characters are rejected.

These flags prevent automatic replication/archival, not access by a trusted
server console, RCON administrator or server-side script. Do not log config
dumps or expose privileged console access. The native connector logs neither
tokens nor payloads. There are **no PostgreSQL credentials in the game**.
Dvar changes affect new jobs only; each pending job retains its own snapshot.

Each job opens a separate Winsock connection (no shared engine HTTP state):

```text
POST /rpc HTTP/1.1
Host: 127.0.0.1:8766
Authorization: Bearer <privately provisioned token>
Content-Type: application/x-www-form-urlencoded
Accept: text/plain
Connection: close
Content-Length: <encoded body bytes>

op=<percent encoded>&guid=<percent encoded>&event_id=<percent encoded>&payload=<percent encoded>
```

All non-unreserved bytes are percent-encoded (including `+`, `&`, `=`, CR/LF
and UTF-8 bytes); field data cannot inject HTTP headers or extra form fields.
The encoded body is capped at 16 KiB. Return HTTP 200 for success. Non-200
responses are accepted only with a valid `ERR|...` body. Send `Content-Length`
or close-delimited HTTP/1.0/1.1; chunked transfer coding, redirects, duplicate
length headers, NUL and truncated bodies are rejected. Headers have an 8 KiB
cap. Local plaintext HTTP is intentional; remote transport is not supported.
The service must bind loopback, authenticate the bearer token, validate each
operation and enforce PostgreSQL transaction/idempotency semantics itself.

## Concurrency, lifecycle and failure semantics

- Two Win32 worker threads; 256 total outstanding slots including queued,
  running **and unconsumed completed** jobs; fixed upper memory bound (~13 MiB).
  No unbounded secondary queue or per-player pointers.
- Only the engine thread calls Scr/Cvar. Workers use Win32, Winsock and C data;
  configuration, arguments and results are copied, not engine-owned pointers.
  State/results are published under a critical section. Input construction and
  a bounded scan/copy are the only submit-side work; no engine-thread networking.
- Nonblocking connect/send/receive use one absolute **5-second network deadline
  per job after dequeue**, with `SO_SNDTIMEO`/`SO_RCVTIMEO` additionally set.
  Queue time is not included; a full backlog can take several minutes. FIFO
  dequeue order with two workers does not guarantee transaction completion
  order; service revision/event-id rules must handle concurrency.
- No retries. A timeout/disconnect is an **unknown commit outcome**, not proof
  of rollback. Keep `event_id` stable when the caller chooses to retry; the
  backend must deduplicate it. Never blindly repeat XP mutations with new IDs.
- Player disconnects and script/map restarts do not abort accepted work.
  Completed orphan results expire after 60 seconds (worker sweeps every second,
  and every public call sweeps). Pending jobs are never collected or reused.
- Positive handles increase through `INT_MAX` and never wrap/reuse during the
  process. On exhaustion, submit returns 0 until process restart; stale integer
  handles cannot alias a new request. Unsigned `GetTickCount` deltas make short
  deadlines/TTL safe over the Windows tick-counter rollover.
- Workers and their storage intentionally live for the **executable's process
  lifetime** (no DLL/plugin unload path, no C++ destructors racing threads).
  Normal game/map shutdown does not free worker state. OS process termination
  ends outstanding work; durable commit guarantees belong to the service.

## Tests

```powershell
.\build-server.ps1 -Test
python .\tools\test_connector.py --slow
```

Tests use the real native transport compiled as a separate PE i386 harness and
an ephemeral loopback mock. They cover form encoding/auth, loopback/header
validation, encoded-body boundary, nonblocking pending/status/consume/cancel,
full queue, no handle reuse, concurrent/orphan completion, HTTP error responses,
connection refusal, total deadline under trickle, reply/line/header caps,
CRLF handling, truncation, chunk rejection, and invalid handles. `--slow` adds
the real 60-second completed-result TTL check. Tests never touch live servers.
