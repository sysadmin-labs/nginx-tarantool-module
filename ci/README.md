# What is here, and what is missing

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

**There is no reload gate yet.** A reload test has to ask the module a
question only it can answer, which with a Tarantool at hand is now
possible: a call before `nginx -s reload` and one after, on the new
workers. It has not been written, so the reload workflow is absent
rather than present and passing on something it does not check.
