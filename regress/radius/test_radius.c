/*
 * Copyright (c) 2026 David Linder
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * Unit test for iked/radius.c.  The rest of iked is stubbed, a UDP socket
 * on 127.0.0.1 plays the RADIUS server.  Every test runs in
 * its own child process so a crash only fails that test.
 */

#include <sys/types.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include <err.h>
#include <event.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include <radius.h>

#include "iked.h"
#include "ikev2.h"
#include "eap.h"

#define SECRET		"testing123"

#define CHECK(e) do {							\
	if (!(e)) {							\
		printf("#   %s:%d: CHECK(%s) failed\n",			\
		    __FILE__, __LINE__, #e);				\
		fflush(stdout);						\
		_exit(1);						\
	}								\
} while (0)

/*
 * Stubs for the parts of iked radius.c depends on
 */
static int	 n_send_ike_e, n_sa_free, last_state;

void
timer_set(struct iked *env, struct iked_timer *tmr,
    void (*cb)(struct iked *, void *), void *arg)
{
	tmr->tmr_env = env;
	tmr->tmr_cb = cb;
	tmr->tmr_cbarg = arg;
}

void
timer_add(struct iked *env, struct iked_timer *tmr, int timeout)
{
}

void
timer_del(struct iked *env, struct iked_timer *tmr)
{
}

void
sa_state(struct iked *env, struct iked_sa *sa, int state)
{
	sa->sa_state = last_state = state;
}

void
sa_free(struct iked *env, struct iked_sa *sa)
{
	n_sa_free++;
}

int
ikev2_send_ike_e(struct iked *env, struct iked_sa *sa, struct ibuf *buf,
    uint8_t firstpayload, uint8_t exchange, int response)
{
	n_send_ike_e++;
	return (0);
}

int
ikev2_ike_sa_delete(struct iked *env, struct iked_sa *sa)
{
	return (0);
}

void
ikev2_ike_sa_setreason(struct iked_sa *sa, char *reason)
{
	sa->sa_reason = reason;
}

const char *
ikev2_ikesa_info(uint64_t spi, const char *msg)
{
	return ("");
}

int
ikev2_print_id(struct iked_id *id, char *idstr, size_t idstrlen)
{
	strlcpy(idstr, "FQDN/peer", idstrlen);
	return (0);
}

static __inline int
sa_cmp(struct iked_sa *a, struct iked_sa *b)
{
	if (a->sa_hdr.sh_ispi > b->sa_hdr.sh_ispi)
		return (-1);
	if (a->sa_hdr.sh_ispi < b->sa_hdr.sh_ispi)
		return (1);
	return (0);
}
RB_GENERATE(iked_sas, iked_sa, sa_entry, sa_cmp);

/*
 * Fixtures
 */
static struct iked		 env;
static struct iked_policy	 pol;
static int			 peer = -1;	/* RADIUS server */
static struct sockaddr_storage	 peer_from;
static socklen_t		 peer_fromlen;

static void
set_loopback(struct sockaddr_storage *ss, in_port_t port)
{
	struct sockaddr_in	*sin = (struct sockaddr_in *)ss;

	memset(ss, 0, sizeof(*ss));
	sin->sin_family = AF_INET;
#ifdef HAVE_SOCKADDR_SA_LEN
	sin->sin_len = sizeof(*sin);
#endif
	sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sin->sin_port = port;
}

/* bound UDP socket on 127.0.0.1, its address in *ss */
static int
udp_socket(struct sockaddr_storage *ss)
{
	socklen_t	 len = sizeof(struct sockaddr_in);
	int		 s;

	set_loopback(ss, 0);
	if ((s = socket(AF_INET, SOCK_DGRAM, 0)) == -1 ||
	    bind(s, (struct sockaddr *)ss, len) == -1 ||
	    getsockname(s, (struct sockaddr *)ss, &len) == -1)
		err(1, "udp_socket");
	return (s);
}

static void
env_init(void)
{
	memset(&env, 0, sizeof(env));
	TAILQ_INIT(&env.sc_radauthservers);
	TAILQ_INIT(&env.sc_radacctservers);
	TAILQ_INIT(&env.sc_radcfgmaps);
	TAILQ_INIT(&env.sc_raddaes);
	TAILQ_INIT(&env.sc_raddaeclients);
	RB_INIT(&env.sc_sas);
	env.sc_radauth.max_tries = env.sc_radacct.max_tries = 3;
	memset(&pol, 0, sizeof(pol));
	pol.pol_auth.auth_eap = EAP_TYPE_RADIUS;
}

static struct iked_radserver *
add_server(int accounting)
{
	struct iked_radserver	*server;
	struct sockaddr_storage	 ss, local;

	peer = udp_socket(&ss);
	if ((server = calloc(1, sizeof(*server) + sizeof(SECRET))) == NULL)
		err(1, "calloc");
	strlcpy(server->rs_secret, SECRET, sizeof(SECRET));
	server->rs_sock = udp_socket(&local);
	if (connect(server->rs_sock, (struct sockaddr *)&ss,
	    sizeof(struct sockaddr_in)) == -1)
		err(1, "connect");
	server->rs_env = &env;
	server->rs_accounting = accounting;
	memcpy(&server->rs_sockaddr, &ss, sizeof(ss));
	TAILQ_INIT(&server->rs_reqs);
	TAILQ_INSERT_TAIL(accounting ? &env.sc_radacctservers :
	    &env.sc_radauthservers, server, rs_entry);
	return (server);
}

static struct iked_sa *
new_sa(uint64_t ispi, const char *eapid)
{
	struct iked_sa	*sa;

	if ((sa = calloc(1, sizeof(*sa))) == NULL)
		err(1, "calloc");
	sa->sa_hdr.sh_ispi = ispi;
	sa->sa_policy = &pol;
	set_loopback(&sa->sa_local.addr, htons(4500));
	set_loopback(&sa->sa_peer.addr, htons(4500));
	if (eapid != NULL)
		sa->sa_eapid = strdup(eapid);
	RB_INSERT(iked_sas, &env.sc_sas, sa);
	return (sa);
}

/* EAP response of the given type, as received from the IKE peer */
static struct iked_message *
eap_msg(uint8_t type, const void *data, size_t len)
{
	static struct iked_message	 msg;
	struct eap_message		 eap;

	memset(&msg, 0, sizeof(msg));
	eap.eap_code = EAP_CODE_RESPONSE;
	eap.eap_id = 0;
	eap.eap_length = htons(sizeof(eap) + len);
	eap.eap_type = type;
	if ((msg.msg_eapmsg = ibuf_new(&eap, sizeof(eap))) == NULL ||
	    ibuf_add(msg.msg_eapmsg, data, len) == -1)
		err(1, "ibuf");
	if (type == EAP_TYPE_IDENTITY)
		msg.msg_eap.eam_identity = strndup(data, len);
	return (&msg);
}

/* wait up to timeout ms for a packet on the peer socket */
static RADIUS_PACKET *
peer_recv(int timeout)
{
	struct pollfd	 pfd = { peer, POLLIN, 0 };

	if (poll(&pfd, 1, timeout) <= 0)
		return (NULL);
	peer_fromlen = sizeof(peer_from);
	return (radius_recvfrom(peer, 0, (struct sockaddr *)&peer_from,
	    &peer_fromlen));
}

static void
peer_reply(RADIUS_PACKET *res)
{
	if (radius_sendto(peer, res, 0, (struct sockaddr *)&peer_from,
	    peer_fromlen) == -1)
		err(1, "sendto");
}

/*
 * Tests
 */

/* Identity -> Access-Request -> Access-Accept with MPPE keys, IP, Class */
static void
test_access_accept(void)
{
	struct iked_radserver	*server;
	struct iked_sa		*sa;
	RADIUS_PACKET		*req, *res;
	struct sockaddr_in	*sin;
	struct in_addr		 ip;
	uint8_t			 key[32], eapsucc[] = { 3, 1, 0, 4 };
	char			 user[64];

	env_init();
	server = add_server(0);
	sa = new_sa(0x1111, NULL);

	CHECK(iked_radius_request(&env, sa,
	    eap_msg(EAP_TYPE_IDENTITY, "alice", 5)) == 0);
	CHECK((req = peer_recv(1000)) != NULL);
	CHECK(radius_get_code(req) == RADIUS_CODE_ACCESS_REQUEST);
	CHECK(radius_check_message_authenticator(req, SECRET) == 0);
	CHECK(radius_get_string_attr(req, RADIUS_TYPE_USER_NAME, user,
	    sizeof(user)) == 0 && strcmp(user, "alice") == 0);
	CHECK(radius_has_attr(req, RADIUS_TYPE_EAP_MESSAGE));

	res = radius_new_response_packet(RADIUS_CODE_ACCESS_ACCEPT, req);
	inet_pton(AF_INET, "10.66.0.50", &ip);
	radius_put_ipv4_attr(res, RADIUS_TYPE_FRAMED_IP_ADDRESS, ip);
	radius_put_raw_attr(res, RADIUS_TYPE_CLASS, "gold", 4);
	memset(key, 0xa5, sizeof(key));
	radius_put_mppe_recv_key_attr(res, key, sizeof(key), SECRET);
	radius_put_mppe_send_key_attr(res, key, sizeof(key), SECRET);
	radius_put_raw_attr(res, RADIUS_TYPE_EAP_MESSAGE, eapsucc,
	    sizeof(eapsucc));
	radius_put_message_authenticator(res, SECRET);
	radius_set_response_authenticator(res, SECRET);
	peer_reply(res);

	iked_radius_on_event(server->rs_sock, EV_READ, server);
	CHECK(last_state == IKEV2_STATE_AUTH_SUCCESS);
	CHECK(n_send_ike_e == 1);
	CHECK(sa->sa_eapmsk != NULL && ibuf_size(sa->sa_eapmsk) == 64);
	CHECK(sa->sa_eapid != NULL && strcmp(sa->sa_eapid, "alice") == 0);
	CHECK(sa->sa_eapclass != NULL && ibuf_size(sa->sa_eapclass) == 4);
	CHECK(sa->sa_rad_addr != NULL);
	sin = (struct sockaddr_in *)&sa->sa_rad_addr->addr;
	CHECK(sin->sin_addr.s_addr == ip.s_addr);
}

/* A non-identity EAP response before the identity must be rejected */
static void
test_eap_before_identity(void)
{
	struct iked_sa	*sa;
	uint8_t		 nak = EAP_TYPE_MSCHAP_V2;

	env_init();
	add_server(0);
	sa = new_sa(0x2222, NULL);
	CHECK(iked_radius_request(&env, sa,
	    eap_msg(EAP_TYPE_NAK, &nak, 1)) == -1);
}

static const struct {
	const char	*name;
	void		(*fn)(void);
} tests[] = {
	{ "Access-Accept sets MSK, address and Class", test_access_accept },
	{ "EAP response before identity rejected", test_eap_before_identity },
};

int
main(int argc, char *argv[])
{
	size_t	 i;
	int	 status, failed = 0, verbose = argc > 1 &&
		    strcmp(argv[1], "-v") == 0;
	pid_t	 pid;

	log_init(1, LOG_DAEMON);
	log_setverbose(verbose ? 2 : 0);

	for (i = 0; i < nitems(tests); i++) {
		fflush(stdout);
		if ((pid = fork()) == -1)
			err(1, "fork");
		if (pid == 0) {
			if (!verbose)
				(void)freopen("/dev/null", "w", stderr);
			tests[i].fn();
			_exit(0);
		}
		if (waitpid(pid, &status, 0) == -1)
			err(1, "waitpid");
		if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
			printf("ok %zu - %s\n", i + 1, tests[i].name);
		else {
			printf("not ok %zu - %s%s\n", i + 1, tests[i].name,
			    WIFSIGNALED(status) ? " (crashed)" : "");
			failed = 1;
		}
	}
	printf("1..%zu\n", nitems(tests));
	return (failed);
}
