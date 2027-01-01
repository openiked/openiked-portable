/* 	$OpenBSD: tests.c,v 1.1 2017/05/29 20:59:28 markus Exp $ */
/*
 * Regress test for iked payload parser
 *
 * Placed in the public domain
 */

#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>

#include <event.h>

#include "iked.h"
#include "test_helper.h"

void parser_fuzz_tests(void);
void pubkey_id_tests(void);

void
pubkey_id_tests(void)
{
	TEST_START("pubkey id filename accepts a normal fqdn");
	ASSERT_INT_EQ(id_filename_ok("fqdn/vpn.example.com"), 1);
	TEST_DONE();

	TEST_START("pubkey id filename accepts a ufqdn");
	ASSERT_INT_EQ(id_filename_ok("ufqdn/user@example.com"), 1);
	TEST_DONE();

	TEST_START("pubkey id filename rejects slash in the value");
	ASSERT_INT_EQ(id_filename_ok("fqdn/other/name"), 0);
	TEST_DONE();

	TEST_START("pubkey id filename rejects parent directory in the value");
	ASSERT_INT_EQ(id_filename_ok("fqdn/../vpn.example.com"), 0);
	TEST_DONE();

	TEST_START("pubkey id filename rejects parent directory");
	ASSERT_INT_EQ(id_filename_ok("fqdn/.."), 0);
	TEST_DONE();

	TEST_START("pubkey id filename rejects current directory");
	ASSERT_INT_EQ(id_filename_ok("fqdn/."), 0);
	TEST_DONE();

	TEST_START("pubkey id filename rejects empty value");
	ASSERT_INT_EQ(id_filename_ok("fqdn/"), 0);
	TEST_DONE();
}

void
tests(void)
{
	pubkey_id_tests();
	parser_fuzz_tests();
}
