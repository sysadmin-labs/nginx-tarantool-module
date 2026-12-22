#!/bin/sh
#
# Fetch the Tarantool the live tests in t/10-tarantool.t talk to, and print
# the path of its binary:
#
#     TEST_NGINX_TARANTOOL=$(ci/tarantool.sh)
#     export TEST_NGINX_TARANTOOL
#     TEST_NGINX_BINARY=/tmp/nginx-test/sbin/nginx prove -r t/
#
# What is fetched is the package tarantool.io publishes in its own apt
# repository, https://download.tarantool.org/tarantool/release/series-3/.
# Since series 3 that is a static build, one package for every Linux, so
# the same file serves an Ubuntu runner and a Rocky test box alike.  It is
# not installed: the archive is unpacked with ar(1) and tar(1) into
# $TARANTOOL_PREFIX, so nothing outside that directory changes, no
# repository is added and no root is needed.
#
# Version and digest are pinned in .github/versions.env like every other
# input.  The digest is the one the repository's own Packages index lists
# for that version, and that index is covered by the signed InRelease file;
# the pin was harvested by checking that chain once, and from then on the
# digest alone decides.
#
#     TARANTOOL_PREFIX   where to unpack, $CI_WORK/tarantool-<version>
#                        by default
#
# All progress goes to stderr, so stdout carries the path and nothing else.

set -eu

SRC=$(cd "$(dirname "$0")/.." && pwd)
WORK=${CI_WORK:-$SRC/ci-work}

PINS=$SRC/.github/versions.env
[ -r "$PINS" ] || { echo "ci/tarantool.sh: cannot read $PINS" >&2; exit 1; }
# shellcheck source=../.github/versions.env
. "$PINS"

: "${TARANTOOL_VERSION:?TARANTOOL_VERSION is not set in $PINS}"
: "${TARANTOOL_DEB_SHA256:?TARANTOOL_DEB_SHA256 is not set in $PINS}"

# The static build exists for x86_64 only, which is what every runner and
# the Rocky box are.  Anything else is refused here rather than failing
# later with an exec format error.
case $(uname -m) in
x86_64|amd64)
	;;
*)
	echo "ci/tarantool.sh: no static Tarantool build for $(uname -m)" >&2
	exit 1
	;;
esac

PREFIX=${TARANTOOL_PREFIX:-$WORK/tarantool-$TARANTOOL_VERSION}
bin=$PREFIX/usr/bin/tarantool

deb=tarantool_${TARANTOOL_VERSION}-1_amd64.deb
url=https://download.tarantool.org/tarantool/release/series-3/linux-deb/pool/static/main/t/tarantool/$deb

mkdir -p "$WORK"
# Verified on every run, also when the binary is already unpacked: the
# archive is what the pin speaks about, so a cache that drifted is caught
# here and not trusted because a file happens to exist.
"$SRC/ci/fetch-verify.sh" "$url" "$TARANTOOL_DEB_SHA256" "$WORK/$deb" >&2

if [ ! -x "$bin" ]; then
	rm -rf "$PREFIX"
	mkdir -p "$PREFIX"
	(
		cd "$PREFIX"
		ar x "$WORK/$deb" data.tar.gz
		tar xzf data.tar.gz ./usr/bin/tarantool
		rm -f data.tar.gz
	)
fi

# The binary has to run, and it has to be the version that was pinned: a
# package that unpacked to something else would otherwise only show up as
# a test that talks to the wrong server.
got=$("$bin" --version | sed -n '1s/^Tarantool \([0-9.]*\).*/\1/p')
if [ "$got" != "$TARANTOOL_VERSION" ]; then
	echo "ci/tarantool.sh: $bin reports \"$got\", expected $TARANTOOL_VERSION" >&2
	exit 1
fi

echo "ci/tarantool.sh: Tarantool $got in $PREFIX" >&2
echo "$bin"
