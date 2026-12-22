# nginx-tarantool-module

[![Build][build-test-badge]][build-test-link]
[![Lint][lint-badge]][lint-link]
[![CodeQL][codeql-badge]][codeql-link]
[![A/UBSan][sanitizers-badge]][sanitizers-link]
[![Valgrind][valgrind-badge]][valgrind-link]
[![Reload][reload-badge]][reload-link]
[![FreeBSD][freebsd-badge]][freebsd-link]

[build-test-badge]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/build-test.yml/badge.svg
[build-test-link]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/build-test.yml
[lint-badge]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/lint.yml/badge.svg
[lint-link]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/lint.yml
[codeql-badge]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/codeql.yml/badge.svg
[codeql-link]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/codeql.yml
[sanitizers-badge]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/sanitizers.yml/badge.svg
[sanitizers-link]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/sanitizers.yml
[valgrind-badge]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/valgrind.yml/badge.svg
[valgrind-link]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/valgrind.yml
[reload-badge]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/reload.yml/badge.svg
[reload-link]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/reload.yml
[freebsd-badge]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/freebsd.yml/badge.svg
[freebsd-link]: https://github.com/sysadmin-labs/nginx-tarantool-module/actions/workflows/freebsd.yml

Talk to a Tarantool database from nginx over its own binary protocol, and
expose it as a REST or JSON-RPC endpoint. nginx translates between JSON on
the HTTP side and msgpack on the database side, so a stored procedure can
be called without a layer in between.

## Requirements

nginx 1.28 or newer, libyajl and msgpuck.

On FreeBSD both are ports: `devel/yajl` and `devel/msgpuck`. On Debian and
Ubuntu yajl is `libyajl-dev`; msgpuck has no package, and `ci/msgpuck.sh`
builds it from a pinned commit.

## Building

```sh
./configure --add-module=/path/to/nginx-tarantool-module
```

As a loadable module, `--add-dynamic-module=` and then

```nginx
load_module modules/ngx_http_tnt_module.so;
```

## Quick start

```nginx
upstream tnt {
    server 127.0.0.1:3301 max_fails=1 fail_timeout=60s;
    keepalive 16;
}

server {
    location /tnt {
        tnt_pass tnt;
    }

    # the REST form: the first path segment names the function
    location / {
        tnt_http_rest_methods get;
        tnt_pass_http_request on parse_args;
        tnt_pass tnt;
    }
}
```

The JSON-RPC form posts `{"method": "...", "params": [...], "id": 1}` to
the first location and gets `{"id": 1, "result": [...]}` back, `result`
holding what the function returned. A batch, an array of such calls, is
answered with an array in the same order.

Numbers come back in the shortest form that reads back as the same
value. JSON has no infinity and no NaN, so those are written as `null`,
as `JSON.stringify()` does; a function that needs to tell them apart
returns them as strings.

Tarantool's decimal and uuid come back as strings, in the text its own
`json.encode()` gives them: `"-1.50"`, `"1E-7"`,
`"6d6f2c9e-6e2a-4a4c-9b1e-0123456789ab"`. Its other extension types,
datetime, interval and error objects among them, are not rebuilt here;
a result holding one is answered with a JSON-RPC error that names the
type, and the function converts it, with `tostring()` for instance.

A JSON key is always a string. A map key that is a number, a boolean or
nil is written as a string of what it would be as a value, so
`{[5] = 'x', [true] = 'y'}` comes back as `{"5":"x","true":"y"}`. A map
key that is itself an array or a map has no JSON form; such a result is
answered with a JSON-RPC error with code -32603 in the place of the
reply, with HTTP 200 like an error from Tarantool, since the status line
has gone out by the time the result is written.

The REST form takes the function name from the first segment of the
request path, so `GET /myfunc/tail?x=1` calls `myfunc`. The location
prefix is not stripped: under `location /api/` every request calls a
function named `api`. The function gets one argument, a table with
`proto`, `method`, `uri` and `headers`, and with `parse_args` also
`args`. `tnt_method` fixes the name instead of taking it from the path.

nginx connects as Tarantool's guest user, so what a call may do is what
guest has been granted. A function guest may not execute, or a space it
may not read, comes back as Tarantool's access error.

## Errors

An error raised in Tarantool, `box.error` included, comes back with
HTTP 200 as a JSON-RPC error:

```json
{"id": 3, "error": {"message": "...", "code": -37010}}
```

The code is the IPROTO reply type negated, -(32768 + the Tarantool error
code): `box.error{code = 4242}` gives -37010. The one exception is "no
such procedure", which becomes JSON-RPC's -32601.

Errors nginx finds itself, JSON that does not parse or a request that
does not fit a CRUD format, are HTTP 400 with `{"error": {...}}` and no
id. A Tarantool that cannot be reached is a 502, one that does not answer
within `tnt_read_timeout` a 504; nginx then closes that connection, so a
late answer never reaches the next request.

## Directives

27 of them, read out of the module's own command tables, so this is the
whole set and the contexts are the ones the code enforces.

The ones that decide the shape of a setup:

|Directive|What it decides|
|---|---|
|`tnt_pass`|the Tarantool upstream|
|`tnt_http_methods`|which HTTP methods reach the JSON-RPC form|
|`tnt_http_rest_methods`|which reach the REST form|
|`tnt_method`|a fixed method name, so the client does not choose|
|`tnt_pass_http_request`|what of the request is handed over: `parse_args`, `parse_urlencoded`, `pass_body`, `pass_headers_out`, `pass_subrequest_uri`|
|`tnt_allowed_spaces`, `tnt_allowed_indexes`|the space and index ids a CRUD request may name|
|`tnt_multireturn_skip_count`|how much of a multi-value return to drop|

`tnt_allowed_spaces` and `tnt_allowed_indexes` are worth setting whenever
a client can name a space itself, see below. The `tnt_select`, `tnt_insert`,
`tnt_update`, `tnt_replace`, `tnt_upsert` and `tnt_delete` directives map
a location onto one database operation directly, without a stored
procedure in between.

And all of them:

|Directive|Context|Takes|
|---|---|---|
|`tnt_allowed_indexes`|server, location|1 argument|
|`tnt_allowed_spaces`|server, location|1 argument|
|`tnt_buffer_size`|http, server, location|1 argument|
|`tnt_connect_timeout`|http, server, location|1 argument|
|`tnt_delete`|location, if|3 arguments|
|`tnt_http_methods`|http, server, location|1 or more arguments|
|`tnt_http_rest_methods`|http, server, location|1 or more arguments|
|`tnt_in_multiplier`|http, server, location|1 argument|
|`tnt_insert`|location, if|2 arguments|
|`tnt_method`|location, if|1 argument|
|`tnt_multireturn_skip_count`|http, server, location|1 argument|
|`tnt_next_upstream`|http, server, location|1 or more arguments|
|`tnt_next_upstream_timeout`|http, server, location|1 argument|
|`tnt_next_upstream_tries`|http, server, location|1 argument|
|`tnt_out_multiplier`|http, server, location|1 argument|
|`tnt_pass`|location, if|1 argument|
|`tnt_pass_http_request`|http, server, location, if|1 or more arguments|
|`tnt_pass_http_request_buffer_size`|http, server, location|1 argument|
|`tnt_pure_result`|http, server, location|1 argument|
|`tnt_read_timeout`|http, server, location|1 argument|
|`tnt_replace`|location, if|2 arguments|
|`tnt_select`|location, if|6 arguments|
|`tnt_select_limit_max`|server, location|1 argument|
|`tnt_send_timeout`|http, server, location|1 argument|
|`tnt_set_header`|http, server, location|2 arguments|
|`tnt_update`|location, if|3 arguments|
|`tnt_upsert`|location, if|3 arguments|

## CRUD without a stored procedure

```nginx
location /users/get    { tnt_select 512 0 0 10 eq "id=%n"; tnt_pass tnt; }
location /users/insert { tnt_insert 512 "id=%n&name=%s&age=%n"; tnt_pass tnt; }
location /users/update { tnt_update 512 "id=%kn" "name=%s,age=%n"; tnt_pass tnt; }
location /users/delete { tnt_delete 512 0 "id=%n"; tnt_pass tnt; }
```

|Directive|Arguments|
|---|---|
|`tnt_select`|space, index, offset, limit, iterator, format|
|`tnt_insert`, `tnt_replace`|space, format|
|`tnt_delete`|space, index, format|
|`tnt_update`|space, key format, operation format|
|`tnt_upsert`|space, tuple format, operation format|

Spaces and indexes are numeric ids. A format names the request arguments
and their types, `name=%type`, joined with `&` or `,`; the values come
from the query string, or from an `application/x-www-form-urlencoded`
body. The types are `%n` integer, `%d` double, `%f` float, `%s` string
and `%b` boolean; a key of `tnt_update` is written `%kn`, `%ks` ..., an
operation of `tnt_upsert` `%on`, `%os` ... An update or upsert value is
`<op>,<field>,<value>`, the field counted from 1 as in Lua:
`?id=4&name==,2,david&age=%2B,3,1` sets field 2 and adds 1 to field 3.
A literal `+` has to travel as `%2B`, a bare one is a space.
A value for `%n` is a whole integer between -2^63 and 2^64-1, one for
`%d` or `%f` a whole number as `strtod()` reads it; anything else, a
trailing character included, is answered with 400 and does not reach
Tarantool.

Five names are taken from the request instead of the directive, and are
written with two percent signs, which is what the parser compares:
`%%lim`, `%%off`, `%%it`, `%%space_id` and `%%idx_id`. With one percent
sign most of them are refused, but `%space_id` is taken for `%s`, a
string field, because types are matched by their first letters. A limit
above `tnt_select_limit_max` (100) is refused.

The answer is `{"id": 0, "result": [...]}` with the tuples the operation
returned: the selected ones, the inserted or replaced one, the old one
for a delete, the new one for an update. An upsert returns none,
`"result":[]`, whether it inserted or updated; a select shows which.

`tnt_allowed_spaces 512,513` and `tnt_allowed_indexes 0,1` take numeric
ids separated by commas; a name is refused when the configuration is
read. They hold the space and the index of a CRUD location, the ones the
directive fixes and the ones a request picks with `%%space_id` and
`%%idx_id`. A request outside the lists does not reach Tarantool and is
answered with HTTP 400 and code 405 in the body. The lists do not apply
to JSON-RPC or REST calls: what a function may touch is decided by
Tarantool's privileges for guest. A space on the list is still subject
to them as well.

## Testing

```sh
ci/msgpuck.sh                       # where msgpuck has no package
ci/build.sh 1.30.6 /tmp/nginx-test
TEST_NGINX_TARANTOOL=$(ci/tarantool.sh) \
    TEST_NGINX_BINARY=/tmp/nginx-test/sbin/nginx prove -r t/
ci/version.sh
```

`ci/version.sh` holds the version in `src/ngx_http_tnt_version.h` against
`CHANGELOG.md`. The module writes that value to the error log at every
configuration pass, and it had frozen at the release before this one when
the generator that produced the file went away.

`t/00-directives.t` asks what nginx accepts, the part that breaks when
the module meets a newer nginx, and that a request to an unreachable
database fails rather than taking the worker down.

`t/10-tarantool.t` talks to a real Tarantool. `ci/tarantool.sh` fetches
the pinned static build from tarantool.io and prints the path of the
binary; the test file starts it with the schema and functions in
`t/lib/instance.lua` (a space with a primary and a secondary index, one
guest may not read) on `TEST_NGINX_TARANTOOL_PORT`, 3301 by default, and
stops it at the end. It goes through nginx for JSON-RPC and REST calls,
CRUD through the directives, errors from Tarantool, privileges, a slow
function next to an independent location, a read timeout, and a
Tarantool restarted under a running nginx. Without
`TEST_NGINX_TARANTOOL` the file is skipped.

`ci/reload.sh /tmp/nginx-test/sbin/nginx` reloads nginx eight times in a
row with that same Tarantool behind it and after every reload asks the
module for a JSON-RPC call and for a select through a format the new
cycle compiled; it also watches that every old worker generation drains
and that the master keeps no descriptor. `RELOAD_TARANTOOL` names the
binary, else it fetches one through `ci/tarantool.sh`.

## License

BSD 2-Clause. See `LICENSE`.
