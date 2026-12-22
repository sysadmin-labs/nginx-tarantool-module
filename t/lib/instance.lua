-- The Tarantool instance t/10-tarantool.t talks to.
--
-- Started by the test file, not by hand:
--
--     TNT_LISTEN=127.0.0.1:3301 TNT_WORKDIR=/some/empty/dir \
--         tarantool t/lib/instance.lua
--
-- Nothing is kept: the test file hands over an empty directory on every
-- start and writes nothing ahead of the log.  The port opens only after
-- the schema below is complete, so a client that gets the greeting can
-- rely on every space and function being there.  The test waits for the
-- greeting and for nothing else.

local fiber = require('fiber')
local decimal = require('decimal')
local datetime = require('datetime')
local json = require('json')
local uuid = require('uuid')

local listen = assert(os.getenv('TNT_LISTEN'), 'TNT_LISTEN is not set')
local workdir = assert(os.getenv('TNT_WORKDIR'), 'TNT_WORKDIR is not set')

box.cfg{
    work_dir = workdir,
    wal_mode = 'none',
    log = 'tarantool.log',
    log_level = 'info',
}

-- users: id 512, a unique primary index on id (index 0) and a non-unique
-- secondary index on age (index 1).  nginx speaks to it as guest, which
-- may read and write this space and "numbers" below, nothing else.
local users = box.schema.space.create('users', {
    id = 512,
    format = {
        {name = 'id', type = 'unsigned'},
        {name = 'name', type = 'string'},
        {name = 'age', type = 'unsigned'},
    },
})
users:create_index('primary', {parts = {'id'}})
users:create_index('by_age', {parts = {'age'}, unique = false})

users:insert{1, 'alice', 30}
users:insert{2, 'bob', 25}
users:insert{3, 'carol', 25}

-- secret: id 513.  guest gets no privilege on it at all, so whatever
-- nginx is configured to do, Tarantool itself refuses the access.
local secret = box.schema.space.create('secret', {id = 513})
secret:create_index('primary')
secret:insert{1, 'not for guest'}

-- numbers: id 514, one field that takes any number, so what an insert
-- through nginx stored comes back as it was stored.
local numbers = box.schema.space.create('numbers', {
    id = 514,
    format = {{name = 'n', type = 'number'}},
})
numbers:create_index('primary', {parts = {'n'}})

box.schema.user.grant('guest', 'read,write', 'space', 'users')
box.schema.user.grant('guest', 'read,write', 'space', 'numbers')

-- Functions.  Each one is registered and guest may execute exactly these;
-- a call to anything else is refused by Tarantool as well.
local functions = {}

function functions.echo(...)
    return ...
end

function functions.add(a, b)
    return a + b
end

-- An error raised the way an application raises one.  The reason goes
-- back to the client verbatim, so it can carry quotes, a backslash or a
-- line break.
function functions.fail(reason)
    box.error({code = 4242, reason = reason})
end

-- Runs with the caller's privileges, so for guest this is an access
-- error from Tarantool, not data.
function functions.peek_secret()
    return box.space.secret:get{1}
end

-- The REST form hands the request over as one table.  An array comes
-- back and not a map, so the order of the JSON is fixed.
function functions.rest_fn(req)
    return {req.method, req.uri, req.args and req.args.x}
end

-- Numbers JSON has no form for, next to one it has.
function functions.not_numbers()
    return {1/0, -1/0, 0/0, 1.5}
end

-- Maps whose keys are not strings, one of them after a nested map, and
-- one whose key is a table.
local map = {__serialize = 'map'}

function functions.odd_keys()
    return setmetatable({a = setmetatable({b = 1}, map), [5] = 'x'}, map),
           setmetatable({[true] = 't', [1.5] = 'f', [-3] = 'i'}, map),
           {setmetatable({k = setmetatable({[7] = 'deep'}, map)}, map)}
end

function functions.table_key()
    return setmetatable({[{1, 2}] = 'x'}, map)
end

-- Values of Tarantool's msgpack extensions, and what Tarantool's own
-- json.encode() makes of them, which is what the test holds nginx to.
function functions.ext_values()
    local values = {
        decimal.new('-1.50'), decimal.new('0'), decimal.new('-0'),
        decimal.new('1e3'), decimal.new('0.0000001'), decimal.new('0.000001'),
        decimal.new('123456789012345678901234567890.12345678'),
        decimal.new('1.2345e20'), decimal.new('-12.3e-8'),
        decimal.new('99999999999999999999999999999999999999'),
        uuid.fromstr('6d6f2c9e-6e2a-4a4c-9b1e-0123456789ab'),
    }
    return values, json.encode(values)
end

function functions.a_datetime()
    return {1, datetime.new({year = 2026, month = 12, day = 22}), 2}
end

-- Which connection the call came in on, as Tarantool sees its far end.
-- Two calls with the same answer went over one kept connection.
function functions.peer()
    return box.session.peer()
end

-- Which process answered.  The restart test asks before and after.
function functions.whoami()
    return box.info.pid
end

-- A call that does not return until release() is called, and how many
-- are waiting.  The test holds one open on purpose and asks nginx for
-- something else meanwhile; the gate turns that into a state the test
-- waits for instead of a delay it guesses.  60 seconds is only the bound
-- after which a forgotten call gives up on its own.
local gate = fiber.cond()
local returned = fiber.cond()
local waiting = 0

function functions.slow()
    waiting = waiting + 1
    gate:wait(60)
    waiting = waiting - 1
    returned:broadcast()
    return 'slow call done'
end

function functions.waiting()
    return waiting
end

function functions.release()
    local n = waiting
    gate:broadcast()
    return n
end

-- release(), but answering only after every call it released.  Fibers
-- take turns, so a released call that has signalled here has also
-- written its answer before this one gets to run again: on a shared
-- connection the old answers are on the wire ahead of this one.
function functions.release_after()
    local n = waiting
    gate:broadcast()
    while waiting > 0 do
        returned:wait(60)
    end
    return 'released ' .. n
end

for name, fn in pairs(functions) do
    rawset(_G, name, fn)
    box.schema.func.create(name)
    box.schema.user.grant('guest', 'execute', 'function', name)
end

-- Only now is the instance complete, so only now does it listen.
box.cfg{listen = listen}
