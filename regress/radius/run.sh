#!/bin/sh
#
# Copyright (c) 2026 David Linder
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
#
# RADIUS regression test.  Runs in Docker:
#   radius  FreeRADIUS (auth, accounting, DAE client via radclient)
#   iked    iked built from this tree (ASan/UBSan), EAP via RADIUS
#   client  strongSwan, EAP-MSCHAPv2
#
# The host kernel needs PF_KEY (modprobe af_key) and XFRM.
# Set KEEP=1 to keep the containers for debugging.

set -u

HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
P=${RADTEST_PREFIX:-iked-radtest}
NET=${RADTEST_NET:-172.30.99}
IMG=$P-img
WORK=$(mktemp -d "${TMPDIR:-/tmp}/radtest.XXXXXX")
DETAIL="/var/log/freeradius/radacct/$NET.2/detail-*"
fail=0
n=0

cleanup() {
	if [ -z "${KEEP:-}" ]; then
		docker rm -f $P-radius $P-iked $P-client >/dev/null 2>&1
		docker network rm $P-net >/dev/null 2>&1
		# the containers run as root, so are the files they wrote
		docker run --rm -v "$WORK":/w $IMG \
		    find /w -mindepth 1 -delete >/dev/null 2>&1
		rm -rf "$WORK"
	fi
}
trap cleanup EXIT

ok() {
	n=$((n + 1))
	if [ "$1" -eq 0 ]; then
		echo "ok $n - $2"
	else
		echo "not ok $n - $2"
		fail=1
	fi
}

# wait <seconds> <command...>: retry until the command succeeds
wait_for() {
	t=$1; shift
	while [ "$t" -gt 0 ]; do
		"$@" >/dev/null 2>&1 && return 0
		sleep 1
		t=$((t - 1))
	done
	return 1
}

die() {
	echo "Bail out! $*"
	exit 1
}

subst() {
	sed -e "s/@NET@/$NET/g" -e "s/@PASS@/${2:-}/g" "$HERE/$1"
}

radacct() {
	docker exec $P-radius sh -c "cat $DETAIL"
}

# client <password>: initiate as alice
client() {
	subst swanctl.conf.in "$1" > "$WORK/swanctl.conf"
	docker exec $P-client sh -c 'cp /w/swanctl.conf /etc/swanctl/conf.d/t.conf &&
	    swanctl --load-all >/dev/null 2>&1 && swanctl --initiate --child net'
}

docker build -q -t $IMG "$HERE" >/dev/null || die "docker build"

echo "# building iked"
docker run --rm -v "$SRC":/src:ro -v "$WORK":/w $IMG sh -c '
    cmake -S /src -B /w/build -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_INSTALL_PREFIX=/usr -DCMAKE_INSTALL_SYSCONFDIR=/etc \
      -DCMAKE_C_FLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
      -DCMAKE_EXE_LINKER_FLAGS="-fsanitize=address,undefined" >/dev/null &&
    cmake --build /w/build -j "$(nproc)" >/w/build.log 2>&1' ||
	{ tail -50 "$WORK/build.log"; die "iked build"; }

# PKI
docker run --rm -v "$WORK":/w -w /w $IMG sh -c '
    openssl req -x509 -newkey rsa:2048 -nodes -keyout ca.key -out ca.crt \
      -days 2 -subj "/CN=radtest CA" &&
    openssl req -newkey rsa:2048 -nodes -keyout local.key -out vpn.csr \
      -subj "/CN=vpn.test" &&
    printf "subjectAltName=DNS:vpn.test\n" > ext.cnf &&
    openssl x509 -req -in vpn.csr -CA ca.crt -CAkey ca.key \
      -CAcreateserial -out vpn.crt -days 2 -extfile ext.cnf' \
	>/dev/null 2>&1 || die "pki"
subst iked.conf.in > "$WORK/iked.conf"

docker network create --subnet $NET.0/24 $P-net >/dev/null || die "network"

docker run -d --name $P-radius --network $P-net --ip $NET.10 \
    -v "$HERE":/t:ro $IMG sh -c '
    cp /t/clients.conf /etc/freeradius/3.0/clients.conf &&
    cp /t/users /etc/freeradius/3.0/mods-config/files/authorize &&
    exec freeradius -X' >/dev/null || die "radius"

# setarch -R: older ASan runtimes crash at startup ("DEADLYSIGNAL") on
# hosts with vm.mmap_rnd_bits=32, e.g. the GitHub Ubuntu runners
docker run -d --name $P-iked --network $P-net --ip $NET.2 --privileged \
    -e ASAN_OPTIONS=detect_leaks=0 -e UBSAN_OPTIONS=print_stacktrace=1 \
    -v "$WORK":/w $IMG sh -c '
    mkdir -p /etc/iked/ca /etc/iked/certs /etc/iked/crls /etc/iked/private \
      /etc/iked/pubkeys/ipv4 /etc/iked/pubkeys/ipv6 \
      /etc/iked/pubkeys/fqdn /etc/iked/pubkeys/ufqdn &&
    cp /w/ca.crt /etc/iked/ca/ && cp /w/vpn.crt /etc/iked/certs/ &&
    cp /w/local.key /etc/iked/private/ && cp /w/iked.conf /etc/iked.conf &&
    chmod 600 /etc/iked/private/local.key /etc/iked.conf &&
    ip addr add 192.168.77.1/32 dev lo &&
    exec setarch "$(uname -m)" -R /w/build/iked/iked -dvv -f /etc/iked.conf' \
	>/dev/null || die "iked"

docker run -d --name $P-client --network $P-net --ip $NET.3 --privileged \
    -v "$WORK":/w $IMG sh -c '
    cp /w/ca.crt /etc/swanctl/x509ca/ && exec /usr/lib/ipsec/charon' \
	>/dev/null || die "client"

# iked sends Accounting-On once it is ready
wait_for 60 sh -c "docker exec $P-radius sh -c 'cat $DETAIL' |
    grep -q Accounting-On"
r=$?
ok $r "Accounting-On received"
if [ $r -ne 0 ]; then
	docker logs $P-iked 2>&1 | tail -20 | sed 's/^/#   /'
	die "iked not ready"
fi

# successful EAP-MSCHAPv2 via RADIUS
out=$(client alicepw 2>&1)
echo "$out" | grep -q "IKE_SA rw.* established"
ok $? "EAP-MSCHAPv2 via RADIUS establishes IKE SA"

docker exec $P-client ip -4 addr show | grep -q "10.66.0.50/"
ok $? "Framed-IP-Address assigned"

docker exec $P-client ping -c 2 -W 2 192.168.77.1 >/dev/null
ok $? "traffic through tunnel"

wait_for 10 sh -c "docker exec $P-radius sh -c 'cat $DETAIL' |
    grep -A10 'Acct-Status-Type = Start' | grep -q 'User-Name = \"alice\"'"
ok $? "Accounting Start for alice"

# DAE
out=$(echo 'User-Name = "nobody"' | docker exec -i $P-radius \
    radclient -t 2 -r 1 $NET.2:3799 disconnect daesecret 2>&1)
echo "$out" | grep -q "Disconnect-NAK"
ok $? "DAE Disconnect-NAK for unknown user"

out=$(echo 'User-Name = "alice"' | docker exec -i $P-radius \
    radclient -t 2 -r 1 $NET.2:3799 disconnect wrongsecret 2>&1)
! echo "$out" | grep -q "Received" &&
    docker logs $P-iked 2>&1 | grep -q "bad response authenticator"
ok $? "DAE request with wrong secret ignored"

out=$(echo 'User-Name = "alice"' | docker exec -i $P-radius \
    radclient -t 2 -r 1 $NET.2:3799 disconnect daesecret 2>&1)
echo "$out" | grep -q "Disconnect-ACK"
ok $? "DAE Disconnect-ACK for alice"

wait_for 10 sh -c "docker exec $P-client swanctl --list-sas | grep -q . && exit 1 || exit 0"
ok $? "IKE SA removed after disconnect"

wait_for 10 sh -c "docker exec $P-radius sh -c 'cat $DETAIL' |
    grep -q 'Acct-Terminate-Cause = Admin-Reset'"
ok $? "Accounting Stop with Admin-Reset"

# wrong password
out=$(client wrongpw 2>&1)
echo "$out" | grep -q "received EAP_FAILURE"
ok $? "wrong password rejected"

docker logs $P-iked 2>&1 | grep -q "received Access-Reject for alice"
ok $? "iked logs Access-Reject"

# sanitizers
docker logs $P-iked 2>&1 | grep -E "ERROR: AddressSanitizer|runtime error:" &&
	san=1 || san=0
ok $san "no sanitizer reports"

echo "1..$n"
if [ $fail -ne 0 ]; then
	echo "# iked log tail:"
	docker logs $P-iked 2>&1 | tail -40 | sed 's/^/#   /'
fi
exit $fail
