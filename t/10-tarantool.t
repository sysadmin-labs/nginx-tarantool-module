# A real Tarantool behind nginx.
#
# t/lib/instance.lua sets up a fixed schema: space 512 "users" with a
# primary index on id and a non-unique secondary index on age, space 513
# "secret" that guest may not touch, and a handful of Lua functions.
# This file starts that instance once, before the first block, and stops
# it after the last one; one block restarts it in the middle.
#
#     TEST_NGINX_TARANTOOL       the tarantool binary; ci/tarantool.sh
#                                fetches the pinned one and prints its path
#     TEST_NGINX_TARANTOOL_PORT  where it listens, 3301 by default
#
# Without TEST_NGINX_TARANTOOL the file is skipped, unless
# TEST_NGINX_TARANTOOL_REQUIRED is set: the workflows set it, so a
# continuous integration run that lost its Tarantool fails instead of
# skipping the one file that talks to a database.
#
# The blocks share one database and build on each other's writes, so
# their order is fixed here and not left to TEST_NGINX_NO_SHUFFLE.

use strict;
use warnings;

use Test::Nginx::Socket;

use Cwd qw(abs_path);
use File::Path qw(make_path remove_tree);
use IO::Select;
use IO::Socket::INET;
use JSON::PP ();
use POSIX qw(WNOHANG);
use Time::HiRes qw(time sleep);

my $tarantool = $ENV{TEST_NGINX_TARANTOOL};

if (!$tarantool) {
    if ($ENV{TEST_NGINX_TARANTOOL_REQUIRED}) {
        die "TEST_NGINX_TARANTOOL_REQUIRED is set, TEST_NGINX_TARANTOOL is not\n";
    }
    plan(skip_all => 'TEST_NGINX_TARANTOOL is not set; ci/tarantool.sh fetches one');
}

$ENV{TEST_NGINX_TARANTOOL_PORT} ||= 3301;

my $port = $ENV{TEST_NGINX_TARANTOOL_PORT};
my $script = abs_path('t/lib/instance.lua');
my $workdir = abs_path('t') . '/tarantool-work';
my $owner = $$;

# Every wait in this file is for a state, bounded by this.  It is long
# because under valgrind nginx is an order of magnitude slower; a run
# that is merely slow still passes, one that never gets there fails
# after this long instead of hanging.
my $patience = 60;

our $tnt_pid;

sub slurp {
    my ($file) = @_;
    open my $fh, '<', $file or return "(no $file)\n";
    local $/;
    return <$fh>;
}

sub port_answers {
    my $s = IO::Socket::INET->new(PeerAddr => '127.0.0.1', PeerPort => $port,
                                  Proto => 'tcp', Timeout => 1)
        or return undef;
    my $greeting = '';
    my $sel = IO::Select->new($s);
    while (length($greeting) < 9 && $sel->can_read(1)) {
        last if !sysread($s, $greeting, 128, length $greeting);
    }
    close $s;
    return $greeting =~ /^Tarantool/;
}

sub tnt_start {
    die "something already answers on port $port, refusing to test against it\n"
        if IO::Socket::INET->new(PeerAddr => '127.0.0.1', PeerPort => $port,
                                 Proto => 'tcp', Timeout => 1);

    remove_tree($workdir);
    make_path($workdir);

    my $pid = fork();
    die "fork: $!\n" if !defined $pid;

    if ($pid == 0) {
        $ENV{TNT_LISTEN} = "127.0.0.1:$port";
        $ENV{TNT_WORKDIR} = $workdir;
        open STDIN, '<', '/dev/null';
        open STDOUT, '>', "$workdir/stdout";
        open STDERR, '>&', \*STDOUT;
        { exec $tarantool, $script };
        POSIX::_exit(127);
    }

    $tnt_pid = $pid;

    # The instance opens its port only after the schema is complete, so
    # the greeting is the whole readiness signal.
    my $deadline = time + $patience;
    while (time < $deadline) {
        if (waitpid($pid, WNOHANG) == $pid) {
            undef $tnt_pid;
            die "tarantool exited while starting:\n" . slurp("$workdir/stdout")
                . slurp("$workdir/tarantool.log");
        }
        return $pid if port_answers();
        sleep 0.05;
    }

    die "tarantool did not answer on port $port within ${patience}s\n"
        . slurp("$workdir/tarantool.log");
}

sub tnt_stop {
    return if !$tnt_pid;
    kill 'TERM', $tnt_pid;
    my $deadline = time + $patience;
    while (time < $deadline) {
        if (waitpid($tnt_pid, WNOHANG) == $tnt_pid) {
            undef $tnt_pid;
            return;
        }
        sleep 0.05;
    }
    kill 'KILL', $tnt_pid;
    waitpid($tnt_pid, 0);
    undef $tnt_pid;
}

END {
    tnt_stop() if $$ == $owner;
}

# One HTTP/1.0 exchange with the nginx under test, outside the block's
# own requests; the blocks below that need a step between two requests
# use it.  Returns the status and the body.
sub http_send {
    my ($request) = @_;
    my $s;
    # Test::Nginx's own requests wait for a listening nginx, and under
    # valgrind nginx takes seconds to get there, so this waits as well.
    wait_for('nginx to accept a connection', sub {
        $s = IO::Socket::INET->new(PeerAddr => '127.0.0.1',
                                   PeerPort => server_port_for_client(),
                                   Proto => 'tcp', Timeout => $patience);
        return defined $s;
    });
    syswrite($s, $request);
    return $s;
}

sub http_read {
    my ($s) = @_;
    my $sel = IO::Select->new($s);
    my $buf = '';
    my $deadline = time + $patience;
    while (time < $deadline) {
        last if !$sel->can_read($deadline - time);
        my $n = sysread($s, $buf, 65536, length $buf);
        last if !$n;
    }
    close $s;
    my ($status) = $buf =~ m{^HTTP/1\.[01] (\d{3})};
    my (undef, $body) = split /\r\n\r\n/, $buf, 2;
    return ($status // 'none', $body // '');
}

sub http_get {
    my ($path) = @_;
    return http_read(http_send("GET $path HTTP/1.0\r\nHost: localhost\r\n\r\n"));
}

# Read from a socket until what came so far matches, and leave it open.
sub read_until {
    my ($s, $re) = @_;
    my $sel = IO::Select->new($s);
    my $buf = '';
    my $deadline = time + $patience;
    while ($buf !~ $re) {
        die "gave up after ${patience}s waiting for $re, got: $buf\n"
            if time >= $deadline || !$sel->can_read($deadline - time);
        sysread($s, $buf, 65536, length $buf) or die "closed, got: $buf\n";
    }
    return $buf;
}

sub error_log_has {
    my ($re) = @_;
    return slurp($Test::Nginx::Util::ErrLogFile) =~ $re;
}

sub wait_for {
    my ($what, $test) = @_;
    my $deadline = time + $patience;
    while (time < $deadline) {
        return 1 if $test->();
        sleep 0.05;
    }
    die "gave up after ${patience}s waiting for $what\n";
}

our $slow_call;
our @peers;

# The answer to a request held open across a block, read once the block
# has done what it needs to do while that request waits.
add_response_body_check(sub {
    my ($block, $body, $req_idx) = @_;

    if ($block->name =~ /slow function/ && $req_idx == 1) {
        my ($status, $slow) = http_read($slow_call);
        Test::More::is($status, 200, $block->name . ' - the slow call itself answers');
        Test::More::is($slow, '{"id":0,"result":["slow call done"]}',
                       $block->name . ' - with its own result');
    }

    # Lua does not keep the order of a table's keys, so a reply with
    # maps of several keys is compared as data, after it has parsed.
    if (defined $block->json_result) {
        my $got = eval { JSON::PP->new->decode($body) };
        Test::More::ok(defined $got, $block->name . ' - the reply is JSON')
            or Test::More::diag("$@: $body");
        Test::More::is_deeply($got, JSON::PP->new->decode($block->json_result),
                              $block->name . ' - with the expected data');
    }

    if ($block->name =~ /as Tarantool writes them/) {
        my $got = eval { JSON::PP->new->decode($body) };
        Test::More::ok(defined $got, $block->name . ' - the reply is JSON')
            or Test::More::diag("$@: $body");
        my ($values, $tarantool) = @{ $got->{result} // [] };
        Test::More::is_deeply($values, JSON::PP->new->decode($tarantool // 'null'),
                              $block->name . ' - the same as json.encode() there');
    }

    if ($block->name =~ /is used again/) {
        my @peers = $body =~ /"result":\["([^"]+)"\]/g;
        push @main::peers, @peers;
        if ($req_idx == 2) {
            Test::More::is(scalar(@main::peers), 4, $block->name . ' - four answers');
            Test::More::is(scalar(keys %{{ map { $_ => 1 } @main::peers }}), 1,
                           $block->name . ' - all over one connection');
        }
    }

    if ($block->name =~ /restarted/) {
        Test::More::is($body, qq({"id":0,"result":[$tnt_pid]}),
                       $block->name . ' - answered by the new process');
    }
});

add_block_preprocessor(sub {
    my $block = shift;

    if (!defined $block->http_config) {
        $block->set_value('http_config', <<'_EOC_');
    upstream tnt {
        server 127.0.0.1:$TEST_NGINX_TARANTOOL_PORT;
        keepalive 4;
    }
_EOC_
    }

    if (!defined $block->timeout) {
        $block->set_value('timeout', $patience);
    }

    # The module logs a broken invariant as "[BUG]", at error level
    # where a refused connection would also land.
    if (!defined $block->no_error_log && !defined $block->error_log) {
        $block->set_value('no_error_log', "[alert]\n[crit]\n[BUG");
    }
});

tnt_start() if $tarantool;

plan('no_plan');
no_shuffle();
no_root_location();
repeat_each(1);
run_tests();

__DATA__

=== TEST 1: a JSON-RPC call returns what the function returned
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"add","params":[2,3],"id":7}
--- response_body chomp
{"id":7,"result":[5]}



=== TEST 2: arguments go in as msgpack and come back as the same JSON
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"echo","params":["a",1,-1,true,false,null,{"k":[1,2]},"\u00e4"],"id":1}
--- response_body chomp
{"id":1,"result":["a",1,-1,true,false,null,{"k":[1,2]},"ä"]}



=== TEST 3: a double comes back as the same number
"%f" made 0.1 into 0.100000 and -2.5e-7 into -0.000000, and printed
1e300 as 301 digits past the end of the output buffer.
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"echo","params":[0.1,1.5,-2.5e-7,123456.789,1e300],"id":1}
--- response_body chomp
{"id":1,"result":[0.1,1.5,-2.5e-07,123456.789,1e+300]}



=== TEST 4: infinity and NaN come back as null
JSON has no form for them; "%g" wrote inf, -inf and nan into the reply.
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"not_numbers","params":[],"id":1}
--- response_body chomp
{"id":1,"result":[[null,null,null,1.5]]}



=== TEST 5: a map key that is not a string comes back as one
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"odd_keys","params":[],"id":1}
--- response_body_like: ^\{"id":1,"result":\[
--- json_result
{"id":1,"result":[{"a":{"b":1},"5":"x"},{"true":"t","1.5":"f","-3":"i"},[{"k":{"7":"deep"}}]]}



=== TEST 6: a map key that is an array is refused, not written
The status line is out when the reply is written, so the refusal is a
JSON-RPC error in the place of the reply, like an error from Tarantool.
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"table_key","params":[],"id":1}
--- response_body chomp
{"id":1,"error":{"message":"json formatter: a map key that is an array or a map has no JSON form","code":-32603}}



=== TEST 7: decimal and uuid come back as Tarantool writes them
Ext values used to be stepped over without a trace, [1,,,2].
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"ext_values","params":[],"id":1}
--- response_body_like: ^\{"id":1,"result":\[\["-1\.50","0","-0","1E\+3","1E-7","0\.000001",



=== TEST 8: a datetime is refused with its name, not left out
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"a_datetime","params":[],"id":2}
--- response_body chomp
{"id":2,"error":{"message":"json formatter: a datetime has no JSON form here, convert it in the function","code":-32603}}



=== TEST 9: a reply whose JSON is many times its msgpack still comes back whole
A null is one byte of msgpack and five of JSON, a false one and six.
Both used to run past the end of the output buffer.
--- config
    location /api { tnt_pass tnt; }
--- request eval
[
    "POST /api\n" . '{"method":"echo","params":[' . CORE::join(',', ('null') x 100) . '],"id":1}',
    "POST /api\n" . '{"method":"echo","params":[' . CORE::join(',', ('false') x 300) . '],"id":2}',
]
--- response_body eval
[
    '{"id":1,"result":[' . CORE::join(',', ('null') x 100) . ']}',
    '{"id":2,"result":[' . CORE::join(',', ('false') x 300) . ']}',
]



=== TEST 10: a batch is answered in order, in one array
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
[{"method":"add","params":[1,1],"id":1},{"method":"add","params":[2,2],"id":2}]
--- response_body chomp
[{"id":1,"result":[2]},{"id":2,"result":[4]}]



=== TEST 11: JSON that does not parse never reaches Tarantool
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"add","params":[1,1]
--- error_code: 400
--- response_body chomp
{"error":{"code":-32700,"message":"invalid json"}}



=== TEST 12: box.error comes back as a JSON-RPC error, with HTTP 200
The code is the IPROTO reply type negated: 0x8000 + 4242 = 37010.
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"fail","params":["plain"],"id":3}
--- error_code: 200
--- response_body chomp
{"id":3,"error":{"message":"plain","code":-37010}}



=== TEST 13: a box.error message is escaped like any other string
Quotes, a backslash and a line break, which went out raw before and
made the reply something no JSON parser takes.
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"fail","params":["say \"no\", C:\\tmp\nnext line"],"id":4}
--- response_body chomp
{"id":4,"error":{"message":"say \"no\", C:\\tmp\nnext line","code":-37010}}



=== TEST 14: a function guest may not execute is refused by Tarantool
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"nosuch","params":[],"id":5}
--- response_body chomp
{"id":5,"error":{"message":"Execute access to function 'nosuch' is denied for user 'guest'","code":-32810}}



=== TEST 15: a function reaching into a space guest may not read gets an error, not data
--- config
    location /api { tnt_pass tnt; }
--- request
POST /api
{"method":"peek_secret","params":[],"id":6}
--- response_body chomp
{"id":6,"error":{"message":"Read access to space 'secret' is denied for user 'guest'","code":-32810}}



=== TEST 16: REST: the first path segment names the function, the request is its argument
--- config
    location /rest_fn {
        tnt_http_rest_methods get;
        tnt_pass_http_request on parse_args;
        tnt_pass tnt;
    }
--- request
GET /rest_fn/tail?x=42
--- response_body chomp
{"id":0,"result":[["GET","/rest_fn/tail?x=42","42"]]}



=== TEST 17: REST: the location prefix is not stripped, it is the function name
--- config
    location /api/ {
        tnt_http_rest_methods get;
        tnt_pass tnt;
    }
--- request
GET /api/rest_fn
--- response_body chomp
{"id":0,"error":{"message":"Execute access to function 'api' is denied for user 'guest'","code":-32810}}



=== TEST 18: CRUD through the directives, on both indexes
--- config
    location /users/get     { tnt_select 512 0 0 10 eq "id=%n"; tnt_pass tnt; }
    location /users/by_age  { tnt_select 512 1 0 10 eq "age=%n"; tnt_pass tnt; }
    location /users/insert  { tnt_insert 512 "id=%n&name=%s&age=%n"; tnt_pass tnt; }
    location /users/replace { tnt_replace 512 "id=%n&name=%s&age=%n"; tnt_pass tnt; }
    location /users/update  { tnt_update 512 "id=%kn" "name=%s,age=%n"; tnt_pass tnt; }
    location /users/delete  { tnt_delete 512 0 "id=%n"; tnt_pass tnt; }
--- request eval
[
    "GET /users/get?id=1",
    "GET /users/by_age?age=25",
    "GET /users/insert?id=4&name=dave&age=40",
    "GET /users/insert?id=4&name=dave&age=40",
    "GET /users/replace?id=4&name=dave&age=41",
    # an update operation is "<op>,<field number>,<value>", the field
    # counted from 1; + has to travel as %2B, a bare + is a space
    "GET /users/update?id=4&name==,2,david&age=%2B,3,1",
    "GET /users/get?id=4",
    "GET /users/delete?id=4",
    "GET /users/get?id=4",
]
--- response_body eval
[
    '{"id":0,"result":[[1,"alice",30]]}',
    '{"id":0,"result":[[2,"bob",25],[3,"carol",25]]}',
    '{"id":0,"result":[[4,"dave",40]]}',
    # Tarantool's own message quotes the index and space names
    '{"id":0,"error":{"message":"Duplicate key exists in unique index \"primary\" in space \"users\" with old tuple - [4, \"dave\", 40] and new tuple - [4, \"dave\", 40]","code":-32771}}',
    '{"id":0,"result":[[4,"dave",41]]}',
    '{"id":0,"result":[[4,"david",42]]}',
    '{"id":0,"result":[[4,"david",42]]}',
    '{"id":0,"result":[[4,"david",42]]}',
    '{"id":0,"result":[]}',
]



=== TEST 19: select with a limit and an offset from the request, and the limit capped
--- config
    location /users/page {
        tnt_select_limit_max 2;
        tnt_select 512 0 0 10 all "limit=%%lim&offset=%%off";
        tnt_pass tnt;
    }
--- request eval
[
    "GET /users/page?limit=2&offset=0",
    "GET /users/page?limit=1&offset=2",
    "GET /users/page?limit=3&offset=0",
]
--- error_code eval
[200, 200, 400]
--- response_body eval
[
    '{"id":0,"result":[[1,"alice",30],[2,"bob",25]]}',
    '{"id":0,"result":[[3,"carol",25]]}',
    q({"error":{"code":405,"message":"The input has been reached limits, consider increasing server's settings 'tnt_select_limit_max', 'tnt_allowed_spaces', 'tnt_allowed_indexes'"}}),
]



=== TEST 20: upsert inserts the tuple once, then applies its operations
Tarantool answers an upsert with no tuple at all, so a select shows
what it did.  The second and third upsert only add to the age; the name
they carry is the one an insert would have used, and stays unused.  An
operation without its kind never reaches Tarantool.
--- config
    location /users/get    { tnt_select 512 0 0 10 eq "id=%n"; tnt_pass tnt; }
    location /users/upsert { tnt_upsert 512 "id=%n&name=%s&age=%n" "bump=%on"; tnt_pass tnt; }
--- request eval
[
    "GET /users/upsert?id=7&name=gina&age=20&bump=%2B,3,1",
    "GET /users/get?id=7",
    "GET /users/upsert?id=7&name=other&age=99&bump=%2B,3,1",
    "GET /users/upsert?id=7&name=other&age=99&bump=%2B,3,5",
    "GET /users/get?id=7",
    "GET /users/upsert?id=7&name=other&age=99&bump=3,5",
]
--- error_code eval
[200, 200, 200, 200, 200, 400]
--- response_body eval
[
    '{"id":0,"result":[]}',
    '{"id":0,"result":[[7,"gina",20]]}',
    '{"id":0,"result":[]}',
    '{"id":0,"result":[]}',
    '{"id":0,"result":[[7,"gina",26]]}',
    q({"error":{"code":400,"message":"'bump=' is invalid. Operation type is expecting"}}),
]



=== TEST 21: a tuple that breaks the space format is Tarantool's error
--- config
    location /users/insert { tnt_insert 512 "id=%n&name=%s&age=%n"; tnt_pass tnt; }
--- request
GET /users/insert?id=5&name=eve
--- response_body chomp
{"id":0,"error":{"message":"Tuple field 3 (age) required by space format is missing","code":-32807}}



=== TEST 22: a number from the request is taken whole or refused
The value used to be cut to 15 characters and read with atoll(), so
12345678901234567890 was stored as 123456789012345, abc as 0 and 12x
as 12.  The largest unsigned integer goes in exactly.
--- config
    location /users/insert { tnt_insert 512 "id=%n&name=%s&age=%n"; tnt_pass tnt; }
    location /users/delete { tnt_delete 512 0 "id=%n"; tnt_pass tnt; }
--- request eval
[
    "GET /users/insert?id=8&name=hal&age=18446744073709551615",
    "GET /users/delete?id=8",
    "GET /users/insert?id=8&name=hal&age=18446744073709551616",
    "GET /users/insert?id=abc&name=hal&age=1",
    "GET /users/insert?id=8&name=hal&age=12x",
    "GET /users/insert?id=8&name=hal&age=",
    "GET /users/insert?id=8&name=hal&age=-",
]
--- error_code eval
[200, 200, 400, 400, 400, 400, 400]
--- response_body eval
[
    '{"id":0,"result":[[8,"hal",18446744073709551615]]}',
    '{"id":0,"result":[[8,"hal",18446744073709551615]]}',
    q({"error":{"code":400,"message":"'age=' is invalid. A number is expecting."}}),
    q({"error":{"code":400,"message":"'id=' is invalid. A number is expecting."}}),
    q({"error":{"code":400,"message":"'age=' is invalid. A number is expecting."}}),
    q({"error":{"code":400,"message":"'age=' is invalid. A number is expecting."}}),
    q({"error":{"code":400,"message":"'age=' is invalid. A number is expecting."}}),
]



=== TEST 23: a negative integer and a double from the request reach Tarantool whole
Space 514 takes any number, and an insert answers with what it stored:
INT64_MIN, and a double that needs seventeen significant digits.
--- config
    location /n { tnt_insert 514 "n=%n"; tnt_pass tnt; }
    location /d { tnt_insert 514 "n=%d"; tnt_pass tnt; }
--- request eval
[
    "GET /n?n=-9223372036854775808",
    "GET /n?n=-9223372036854775809",
    "GET /d?n=0.12345678901234568",
    "GET /d?n=1.5x",
]
--- error_code eval
[200, 400, 200, 400]
--- response_body eval
[
    '{"id":0,"result":[[-9223372036854775808]]}',
    q({"error":{"code":400,"message":"'n=' is invalid. A number is expecting."}}),
    '{"id":0,"result":[[0.12345678901234568]]}',
    q({"error":{"code":400,"message":"'n=' is invalid. A number is expecting."}}),
]



=== TEST 24: a form-encoded body fills the format instead of the query string
--- config
    location /users/insert { tnt_insert 512 "id=%n&name=%s&age=%n"; tnt_pass tnt; }
    location /users/delete { tnt_delete 512 0 "id=%n"; tnt_pass tnt; }
--- more_headers
Content-Type: application/x-www-form-urlencoded
--- request eval
["POST /users/insert\nid=6&name=frank&age=50", "POST /users/delete\nid=6"]
--- response_body eval
['{"id":0,"result":[[6,"frank",50]]}', '{"id":0,"result":[[6,"frank",50]]}']



=== TEST 25: a space guest has no privilege on stays shut, even when nginx names it
--- config
    location /secret { tnt_select 513 0 0 10 eq "id=%n"; tnt_pass tnt; }
--- request
GET /secret?id=1
--- response_body chomp
{"id":0,"error":{"message":"Read access to space 'secret' is denied for user 'guest'","code":-32810}}



=== TEST 26: the allow lists decide which space and index a request may name
The last id of a list used to be dropped, so "512" allowed no space
at all and "0,1" only index 0.  A space on the list still answers to
Tarantool's privileges: 513 is allowed in /two and refused by Tarantool.
--- config
    location /one {
        tnt_allowed_spaces 512;
        tnt_allowed_indexes 0,1;
        tnt_select off off 0 10 eq "space=%%space_id&index=%%idx_id&key=%n";
        tnt_pass tnt;
    }
    location /two {
        tnt_allowed_spaces 512,513;
        tnt_select off 0 0 10 eq "space=%%space_id&key=%n";
        tnt_pass tnt;
    }
--- request eval
[
    "GET /one?space=512&index=0&key=1",
    "GET /one?space=512&index=1&key=25",
    "GET /one?space=513&index=0&key=1",
    "GET /one?space=512&index=2&key=1",
    "GET /two?space=513&key=1",
]
--- error_code eval
[200, 200, 400, 400, 200]
--- response_body eval
[
    '{"id":0,"result":[[1,"alice",30]]}',
    '{"id":0,"result":[[2,"bob",25],[3,"carol",25]]}',
    q({"error":{"code":405,"message":"The input has been reached limits, consider increasing server's settings 'tnt_select_limit_max', 'tnt_allowed_spaces', 'tnt_allowed_indexes'"}}),
    q({"error":{"code":405,"message":"The input has been reached limits, consider increasing server's settings 'tnt_select_limit_max', 'tnt_allowed_spaces', 'tnt_allowed_indexes'"}}),
    q({"id":0,"error":{"message":"Read access to space 'secret' is denied for user 'guest'","code":-32810}}),
]



=== TEST 27: a slow function does not hold up the rest of nginx
The slow call is open in Tarantool for the whole block: it returns only
when release() is called, which is the block's second request.  The
first one goes to a location that has nothing to do with Tarantool.
--- config
    location / {
        tnt_http_rest_methods get;
        tnt_pass tnt;
    }
    location = /ok { return 200 "ok\n"; }
--- init
$main::slow_call = main::http_send("GET /slow HTTP/1.0\r\nHost: localhost\r\n\r\n");
main::wait_for('the slow call to be waiting in Tarantool', sub {
    my ($status, $body) = main::http_get('/waiting');
    return $body eq '{"id":0,"result":[1]}';
});
--- request eval
["GET /ok", "GET /release"]
--- response_body eval
["ok\n", '{"id":0,"result":[1]}']



=== TEST 28: a function past tnt_read_timeout is a 504, and its late answer goes nowhere
The abandoned call is still waiting when release() runs, so release()
counts it; the call after that gets its own result and not the
abandoned one's.
--- config
    location = /slow_timeout {
        tnt_method slow;
        tnt_read_timeout 1s;
        tnt_http_rest_methods get;
        tnt_pass tnt;
    }
    location / {
        tnt_http_rest_methods get;
        tnt_pass tnt;
    }
    location /api { tnt_pass tnt; }
--- request eval
[
    "GET /slow_timeout",
    "GET /release",
    "POST /api\n{\"method\":\"add\",\"params\":[20,22],\"id\":9}",
]
--- error_code eval
[504, 200, 200]
--- response_body_like eval
[".*", '^\{"id":0,"result":\[1\]\}$', '^\{"id":9,"result":\[42\]\}$']
--- no_error_log
[alert]
[crit]
[BUG



=== TEST 29: a connection that has delivered everything is used again
A single call, a batch and a single call again through an upstream that
keeps one connection; Tarantool sees them all come in on the same one.
--- http_config
    upstream tnt1 {
        server 127.0.0.1:$TEST_NGINX_TARANTOOL_PORT;
        keepalive 1;
    }
--- config
    location /api { tnt_pass tnt1; }
--- request eval
[
    "POST /api\n" . '{"method":"peer","params":[],"id":1}',
    "POST /api\n" . '[{"method":"peer","params":[],"id":2},{"method":"peer","params":[],"id":3}]',
    "POST /api\n" . '{"method":"peer","params":[],"id":4}',
]
--- response_body_like eval
[qr/^\{"id":1,"result":\["[^"]+"\]\}$/,
 qr/^\[\{"id":2,"result":\["[^"]+"\]\},\{"id":3,"result":\["[^"]+"\]\}\]$/,
 qr/^\{"id":4,"result":\["[^"]+"\]\}$/]



=== TEST 30: a client that leaves in the middle of a batch does not hand its answers to the next request
The batch gets the answer to add() at once; slow() is still waiting when
the client goes away.  The upstream connection owes the rest of the
batch, so it must not go back to the keepalive cache: the next request
on it would read slow()'s late answer as its own.  release_after()
answers only after the call it released, so on a reused connection that
late answer is there first.  tnt1 keeps one connection, so the second
request gets the very one the batch used if it was kept.
--- http_config
    upstream tnt1 {
        server 127.0.0.1:$TEST_NGINX_TARANTOOL_PORT;
        keepalive 1;
    }
    upstream tnt {
        server 127.0.0.1:$TEST_NGINX_TARANTOOL_PORT;
    }
--- config
    location /api { tnt_pass tnt1; }
    location / {
        tnt_http_rest_methods get;
        tnt_pass tnt;
    }
--- init
my $batch = '[{"method":"add","params":[1,2],"id":1},'
          . '{"method":"slow","params":[],"id":2}]';
my $s = main::http_send("POST /api HTTP/1.0\r\nHost: localhost\r\n"
                        . "Content-Length: " . length($batch) . "\r\n\r\n$batch");
main::read_until($s, qr/\[\{"id":1,"result":\[3\]\},/);
main::wait_for('slow() to be waiting in Tarantool', sub {
    my ($status, $body) = main::http_get('/waiting');
    return $body eq '{"id":0,"result":[1]}';
});
close $s;
main::wait_for('nginx to see the client go', sub {
    main::error_log_has(qr/client prematurely closed connection/);
});
--- request
POST /api
{"method":"release_after","params":[],"id":3}
--- response_body chomp
{"id":3,"result":["released 1"]}



=== TEST 31: a batch cut off by tnt_read_timeout does not hand its answers to the next request
The same batch, but the client stays and nginx gives up on Tarantool.
nginx itself drops an upstream connection that timed out, whatever the
module says about keepalive; this holds that.
--- http_config
    upstream tnt1 {
        server 127.0.0.1:$TEST_NGINX_TARANTOOL_PORT;
        keepalive 1;
    }
--- config
    location /cut {
        tnt_read_timeout 1s;
        tnt_pass tnt1;
    }
    location /api { tnt_pass tnt1; }
--- init
my $batch = '[{"method":"add","params":[1,2],"id":1},'
          . '{"method":"slow","params":[],"id":2}]';
my ($status, $body) = main::http_read(main::http_send(
    "POST /cut HTTP/1.0\r\nHost: localhost\r\n"
    . "Content-Length: " . length($batch) . "\r\n\r\n$batch"));
die "the cut batch: $status $body\n" if $body ne '[{"id":1,"result":[3]},';
--- request
POST /api
{"method":"release_after","params":[],"id":4}
--- response_body chomp
{"id":4,"result":["released 1"]}
--- error_log
upstream timed out
--- no_error_log
[alert]
[crit]
[BUG



=== TEST 32: Tarantool restarted under a running nginx is reached again
Before the restart a call leaves a connection in the keepalive pool;
while Tarantool is down a request fails with 502 instead of hanging;
after it is back the same nginx process answers from the new instance.
--- config
    location / {
        tnt_http_rest_methods get;
        tnt_pass tnt;
    }
--- init
my ($status, $body) = main::http_get('/whoami');
Test::More::is("$status $body", qq(200 {"id":0,"result":[$main::tnt_pid]}),
               'restart - the first instance answers');
main::tnt_stop();
($status) = main::http_get('/whoami');
Test::More::is($status, 502, 'restart - with Tarantool down the call fails');
main::tnt_start();
--- request
GET /whoami
--- error_code: 200
--- error_log
connect() failed (111: Connection refused)
--- no_error_log
[alert]
[crit]
[BUG
