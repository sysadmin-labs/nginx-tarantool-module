# Changelog

## Unreleased

### Added

- **The suite talks to a real Tarantool.** `t/10-tarantool.t` starts
  Tarantool 3.9 with the schema and functions in `t/lib/instance.lua`, a
  space with a primary and a secondary index next to one guest may not
  read, and goes through nginx for JSON-RPC calls and batches, the REST
  form, CRUD through `tnt_select`, `tnt_insert`, `tnt_replace`,
  `tnt_update`, `tnt_upsert` and `tnt_delete` on both indexes,
  `box.error` and Tarantool's own errors, privileges, a slow function
  next to a location
  that has nothing to do with it, a read timeout, and Tarantool restarted
  under a running nginx. Until now no request of the suite got past
  building its own query, so the transcoder had never run under the
  sanitizers or valgrind.
- `ci/tarantool.sh` fetches the static Tarantool build from tarantool.io's
  apt repository, pinned by version and digest in `.github/versions.env`,
  and unpacks it without installing anything. Build & Test, A/UBSan and
  Valgrind run the live tests with it and fail when it is missing; the
  FreeBSD run skips the file.
- `ci/reload.sh` and the reload workflow: eight reloads in a row against
  a running Tarantool, static and loadable, with a JSON-RPC call and a
  select through a compiled format after every one, and the worker
  generations, the master's descriptors and the error log watched.

### Fixed

- **A number from the request was cut short or made up.** A CRUD value
  for `%n`, `%d` or `%f` was cut to 15 characters and read with
  `atoll()` or `atof()`, so `12345678901234567890` was stored as
  `123456789012345`, `abc` as 0 and `12x` as 12. It is read whole now,
  over the full range of a 64-bit integer, and a value that is not a
  number is answered with 400.
- **A request could get the answer meant for another client.** The
  module marked the upstream connection as reusable after any part of a
  reply it had parsed. When a client went away in the middle of a batch,
  nginx put the connection back into the `keepalive` cache while
  Tarantool still owed it the rest of the batch, and the next request on
  that connection, from whoever, read those late answers as its own. A
  connection is kept now only when it has delivered every reply it owes
  and nothing beyond. A read timeout in the middle of a reply was not
  affected: nginx drops a connection that timed out by itself.
- **An error from Tarantool could come back as something that is not
  JSON.** The message went out between two quotes exactly as Tarantool
  wrote it, and Tarantool's own messages quote names: a duplicate key
  reads `Duplicate key exists in unique index "primary" in space
  "users"`. A `box.error` reason with a quote, a backslash or a line
  break did the same. The message is escaped like every other string of
  the reply now.
- **A reply could be written past the end of its buffer, and the bytes
  behind it sent to the client.** The JSON for a reply goes into a buffer
  of `tnt_out_multiplier` times the msgpack, but JSON can be six times
  larger: a null is one byte of msgpack and `null,` five of JSON. The
  encoder checked the room for each value and then wrote the `,` or `]`
  after it against a count taken before it, so an echo of 100 nulls ran
  past the end and the response carried heap memory; 300 falses made the
  module give up and cut the response off. The buffer now starts at
  `tnt_out_multiplier` times the reply and doubles up to eight times when
  the JSON needs it, every write is held to the room that is left, and a
  batch keeps back the byte for the separator after each reply.
- **Decimals, uuids and datetimes vanished from the reply.** A value of
  one of Tarantool's msgpack extensions was stepped over without a word,
  so `{1, decimal, uuid, 2}` came back as `[1,,,2]`. Decimal and uuid are
  written as strings now, in the text Tarantool's own `json.encode()`
  gives them. The other extension types, datetime, interval and error
  objects among them, are answered with a JSON-RPC error that names the
  type.
- **A map key that was not a string made the reply invalid JSON.**
  Integer keys were quoted, but booleans, doubles and nil were not, and
  after a nested map not even integers, because the end of the inner map
  cleared the state of the outer one: `{a = {b = 1}, [5] = 'x'}` came
  back as `{"a":{"b":1},5:"x"}`. Every scalar key is written as a string
  now. A key that is an array or a map is answered with a JSON-RPC error
  in the place of the reply; such an error used to close the connection
  in the middle of the response with a `[BUG]` in the log.
- **Infinity and NaN made the reply invalid JSON.** They were written as
  `inf`, `-inf` and `nan`, which no JSON parser takes. They are written
  as `null` now, as `JSON.stringify()` does, so the rest of the reply
  stays readable.
- **Doubles came back with six decimals.** They were printed with `%f`:
  0.1 became 0.100000, -2.5e-7 became -0.000000, and 1e300 a 301-digit
  number written past the end of the buffer. They are printed in the
  shortest form that reads back as the same value now, `0.1`, `-2.5e-07`,
  `1e+300`.
- **`tnt_allowed_spaces` and `tnt_allowed_indexes` dropped the last id
  of their list.** The parser stored an id only when it met a comma, so
  `tnt_allowed_spaces 512` allowed no space at all and
  `tnt_allowed_indexes 0,1` only index 0. Ids went through `atoi()`, so a
  name allowed space 0. The whole list counts now, and a value that is
  not a list of numeric ids is refused when the configuration is read.
- The message for an unknown format type named the special values
  `%lim`, `%off`, `%it`, `%space_id` and `%idx_id` with one percent sign,
  a spelling the parser refuses with that very message. It lists them as
  the parser takes them, `%%lim` and so on, and names the update and
  upsert types it left out.
- **Length fields were stored through misaligned `uint32_t` pointers.**
  The request builder and the transcoder patched a msgpack length into
  place with `*(uint32_t *) p = mp_bswap_u32(n)` at addresses that are
  rarely aligned. That is undefined behaviour, UBSan reported it on
  every request, and a CPU that needs aligned stores may fault on it.
  They go through `mp_store_u32()` now.
- **A reply key the parser does not know shifted a 64-bit bitmap by
  more than 63.** `tp_reply()` set `1ULL << key` for every key of a
  reply, and Tarantool 3 sends `IPROTO_ERROR` (0x52) next to the old
  error string, so every error reply was undefined behaviour. An unknown
  key in the body was not skipped either and left the parser in the
  middle of its value. Keys above 63 stay out of the bitmap, and unknown
  body keys are stepped over.
- **CRUD requests could go out as broken msgpack.** A compiled format
  field took its update key and upsert flags from whatever the pool
  memory held, so a `tnt_select` key could be counted as an update key
  and the request sent with an empty key array; with `NGX_DEBUG_PALLOC`
  every CRUD request came back as `Invalid MsgPack - packet body`. The
  field is cleared before it is filled.
- CI: the sanitizer workflow reads the error log of every test block.
  UBSan's reports from inside a request go to nginx's stderr, which is
  the block's error log, and not under `log_path`, so not one of them
  had been looked at. The first look found nginx's own debug logging
  passing an empty string with a null pointer to `memcpy`, which is
  suppressed in `ci/ubsan.suppress` with the stack that says so.
- README: the REST form takes the function name from the first path
  segment and does not strip the location prefix, so the quick start's
  `GET /api/myfunc` under `location /api/` called `api`, not `myfunc`.
  The example uses `location /` now, and the README describes the CRUD
  directives and their formats, the error replies and the tests.
- CI: the Test::Nginx cache is now keyed by the Perl build, not just by
  the runner OS.  When the hosted image moved to Ubuntu 26.04 the cached
  `~/perl5` tree was restored against a new interpreter and every test
  file died before its first assertion with `loadable library and perl
  binaries are mismatched`, taking Build & Test, A/UBSan and Valgrind
  down together.

## 2.8.1

First release from this repository, carrying on from upstream's v2.7.1. It
continues Tarantool's module, whose history is intact here; their
repository has had no commit since March 2021.

This replaces 2.8.0, whose archive still carried the Python test tree and
`misc/` that the repository had already dropped.

### Fixed

- **The version the module reported was a release behind.**
  `src/ngx_http_tnt_version.h` said v2.7.2. It was generated by a
  Makefile that upstream had, this repository does not, and nothing
  substituted it any more, so the value simply froze -- while
  `ngx_http_tnt_module` writes it to the error log at every
  configuration pass, which makes it the version anybody reading that
  log believes. `src/ngx_http_tnt_version.h.in`, the template with
  `@VERSION_STRING@` in it, went with the generator. `ci/version.sh`
  holds the header against `CHANGELOG.md` in the lint workflow now.

### Changed

- **yajl and msgpuck come from the system, always.** Upstream carried both
  as git submodules and preferred the bundled static libraries whenever
  they happened to be built. A release tarball never contains a submodule,
  so that path was only ever taken by someone building from a full clone,
  while every distribution — the FreeBSD port included — linked the system
  libraries. The submodules are gone and so is the second code path.
- `config` uses the `auto/module` form only, and refuses the build with a
  readable message when the two libraries are missing instead of failing
  later in the compile.
- `third_party/tp.h` moved to `src/`, which is the only file of that
  directory that was ever there.
- Dockerfile, docker-compose.yml, the top-level Makefile and the two
  example nginx.conf files are gone.

- Three one-bit bit-fields are unsigned now. As `ngx_int_t` they could
  not hold the 1 that was assigned to them -- it became -1 -- which clang
  refuses under `-Werror` and which is why the module did not build on
  FreeBSD at all. Every read is a truth test, so the behaviour was the
  same either way; a later `== 1` would not have been.

- The sanitizer workflow builds with `-DNGX_DEBUG_PALLOC=1` and collects
  the reports through `log_path`. nginx redirects its own stderr onto the
  error log file as soon as `error_log` names one, and Test::Nginx always
  names one, so reports written to stderr were lost: ASan was noticed
  only through the worker dying, and UBSan not at all.

### Added

- Continuous integration against nginx 1.28, 1.30 and 1.31, statically and
  dynamically, with sanitizers, valgrind, CodeQL and a FreeBSD run.
- `ci/version.sh`, run by the lint workflow.
- `ci/msgpuck.sh`, which builds msgpuck from a pinned commit where no
  package exists. FreeBSD has `devel/msgpuck` and builds nothing.
- `t/00-directives.t` for what the directives accept and refuse, and that
  an unreachable database fails rather than taking the worker down.
