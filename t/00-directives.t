# The directives parse, and the ones that are wrong are refused.
#
# There is no Tarantool instance here, t/10-tarantool.t has one.  What
# is asked here is what nginx accepts, which is the part that breaks when
# the module meets a newer nginx.

use Test::Nginx::Socket 'no_plan';

repeat_each(1);
run_tests();

__DATA__

=== TEST 1: tnt_pass with an upstream block
--- http_config
    upstream tnt {
        server 127.0.0.1:3301;
    }
--- config
    location /t {
        tnt_pass tnt;
    }
    location /ok { return 200 "ok\n"; }
--- request
GET /ok
--- response_body
ok



=== TEST 2: the REST interface and its method list
--- http_config
    upstream tnt { server 127.0.0.1:3301; }
--- config
    location /t {
        tnt_pass                tnt;
        tnt_http_rest_methods   get post put delete;
        tnt_http_methods        all;
        tnt_method              "api";
        tnt_pass_http_request   on parse_args;
    }
    location /ok { return 200 "ok\n"; }
--- request
GET /ok
--- response_body
ok



=== TEST 3: buffers, timeouts and the upstream fallback
--- http_config
    upstream tnt { server 127.0.0.1:3301; }
--- config
    location /t {
        tnt_pass                     tnt;
        tnt_buffer_size              8k;
        tnt_in_multiplier            2;
        tnt_out_multiplier           2;
        tnt_connect_timeout          5s;
        tnt_read_timeout             30s;
        tnt_send_timeout             30s;
        tnt_next_upstream            error timeout;
        tnt_next_upstream_tries      2;
        tnt_next_upstream_timeout    10s;
        tnt_multireturn_skip_count   2;
    }
    location /ok { return 200 "ok\n"; }
--- request
GET /ok
--- response_body
ok



=== TEST 4: the space and index allow lists
--- http_config
    upstream tnt { server 127.0.0.1:3301; }
--- config
    location /t {
        tnt_pass            tnt;
        tnt_allowed_spaces  512,513;
        tnt_allowed_indexes 0,1;
    }
    location /ok { return 200 "ok\n"; }
--- request
GET /ok
--- response_body
ok



=== TEST 5: the allow lists take ids, a name is refused
A name used to go through atoi() and allow space 0.
--- http_config
    upstream tnt { server 127.0.0.1:3301; }
--- config
    location /t {
        tnt_pass            tnt;
        tnt_allowed_spaces  "users,sessions";
    }
--- must_die



=== TEST 6: a special format name with one percent sign is refused, and the message says how
--- http_config
    upstream tnt { server 127.0.0.1:3301; }
--- config
    location /t {
        tnt_pass   tnt;
        tnt_select 512 0 0 10 eq "limit=%lim&key=%n";
    }
--- must_die
--- error_log
%%lim,%%off,%%it,%%space_id,%%idx_id



=== TEST 7: an unknown REST method is refused
--- http_config
    upstream tnt { server 127.0.0.1:3301; }
--- config
    location /t {
        tnt_pass              tnt;
        tnt_http_rest_methods nosuchmethod;
    }
--- must_die



=== TEST 8: a request without a backend fails, it does not crash
--- http_config
    upstream tnt { server 127.0.0.1:1; }
--- config
    location /t {
        tnt_pass            tnt;
        tnt_connect_timeout 1s;
        tnt_http_methods    all;
        tnt_method          "nothing";
    }
--- request
GET /t
--- error_code: 502
