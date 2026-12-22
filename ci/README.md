# What is here

`build.sh`, `apt-get.sh`, `fetch-verify.sh` and `msgpuck.sh` set up a
build. `tarantool.sh` fetches the Tarantool the live tests talk to: the
static build tarantool.io publishes in its own apt repository, pinned by
version and digest in `.github/versions.env` and unpacked rather than
installed, so it needs no root and serves any x86_64 Linux. `version.sh`
holds the version in the sources against `CHANGELOG.md`, which the lint
workflow runs.

**`t/10-tarantool.t` is the part of the suite that reaches the module's
core.** It starts `t/lib/instance.lua` with a fixed schema and Lua
functions and goes through nginx for calls, CRUD, errors, privileges, a
slow function and a restart of the database. That is the file that runs
`tp_transcode.c` and `json_encoders.c`, so it is what the sanitizer and
valgrind runs are worth anything for. Without `TEST_NGINX_TARANTOOL` it
skips itself; the Ubuntu workflows set `TEST_NGINX_TARANTOOL_REQUIRED`,
so there a missing Tarantool fails the job instead. The FreeBSD run does
not fetch one, and there the file is skipped.

**`reload.sh` reloads nginx eight times in a row** and holds it to what
a reload must not leave behind: a worker generation that does not drain,
a descriptor the master keeps, a worker that died. `reload.conf` is the
part that is this module's: it starts the same Tarantool with
`t/lib/instance.lua`, and the probe after every reload asks it through
nginx for a JSON-RPC call and for a select whose format the new cycle
compiled, each answer checked whole. The upstream keeps connections, so
every generation holds some of its own that have to go with it. The
reload workflow runs it against the static and the loadable build.
