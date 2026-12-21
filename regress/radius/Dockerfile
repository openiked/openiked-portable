# Image for the RADIUS regression test: iked build deps, FreeRADIUS,
# radclient and a strongSwan client.
FROM debian:bookworm
RUN apt-get update && apt-get install -y --no-install-recommends \
	build-essential cmake bison libssl-dev libevent-dev pkg-config \
	freeradius freeradius-utils openssl iproute2 iputils-ping procps \
	strongswan-swanctl strongswan-charon libcharon-extra-plugins libcharon-extauth-plugins \
	libstrongswan-standard-plugins && \
	rm -rf /var/lib/apt/lists/* && \
	useradd -r -d /var/empty -s /usr/sbin/nologin _iked && \
	mkdir -p /var/empty
