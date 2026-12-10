#include <errno.h>

#include <zephyr/fff.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/ztest.h>

#include "zephlet_coap_block2.h"
#include "zephlet_coap_translate.h"

DEFINE_FFF_GLOBALS;

FAKE_VALUE_FUNC(int64_t, k_uptime_ticks);
FAKE_VALUE_FUNC(uint8_t, coap_header_get_type, const struct coap_packet *);
FAKE_VALUE_FUNC(uint16_t, coap_header_get_id, const struct coap_packet *);
FAKE_VALUE_FUNC(uint16_t, coap_next_id);
FAKE_VALUE_FUNC(const uint8_t *, coap_packet_get_payload, const struct coap_packet *, uint16_t *);
FAKE_VALUE_FUNC(int, coap_packet_parse, struct coap_packet *, uint8_t *, uint16_t,
		struct coap_option *, uint8_t);
FAKE_VALUE_FUNC(uint32_t, crc32_ieee, const uint8_t *, size_t);
FAKE_VALUE_FUNC(uint8_t, zephlet_coap_map_return_code, int, bool);
FAKE_VALUE_FUNC(int, zephlet_coap_send_wire, struct coap_resource *, const struct coap_packet *,
		struct sockaddr *, socklen_t, const struct zephlet_coap_reply *, const uint8_t *,
		size_t);
FAKE_VALUE_FUNC(int, zephlet_coap_send_response, struct coap_resource *, struct coap_packet *,
		struct sockaddr *, socklen_t, int, const uint8_t *, size_t);

static struct coap_resource resource;
static const struct zephlet instance;
static const struct zephlet_coap_method method = {.resp_max_size = 1};
static struct net_sockaddr_in peer = {.sin_family = NET_AF_INET, .sin_port = 42};
static struct zephlet_coap_reply sent_reply;
static uint8_t sent_body;

static uint16_t request_mid(const struct coap_packet *req)
{
	return sys_get_be16(&req->data[2]);
}

static const uint8_t *empty_request(const struct coap_packet *req, uint16_t *len)
{
	ARG_UNUSED(req);
	*len = 0;
	return NULL;
}

static int capture_reply(struct coap_resource *res, const struct coap_packet *req,
			 struct sockaddr *addr, socklen_t addr_len,
			 const struct zephlet_coap_reply *reply, const uint8_t *payload, size_t len)
{
	ARG_UNUSED(res);
	ARG_UNUSED(req);
	ARG_UNUSED(addr);
	ARG_UNUSED(addr_len);
	zassert_equal(len, 1);
	sent_reply = *reply;
	sent_body = *payload;
	return 0;
}

static void set_uptime_ms(int64_t uptime)
{
	k_uptime_ticks_fake.return_val = k_ms_to_ticks_ceil64(uptime);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	FFF_RESET_HISTORY();
	RESET_FAKE(k_uptime_ticks);
	RESET_FAKE(coap_header_get_type);
	RESET_FAKE(coap_header_get_id);
	RESET_FAKE(coap_packet_get_payload);
	RESET_FAKE(zephlet_coap_map_return_code);
	RESET_FAKE(zephlet_coap_send_wire);
	RESET_FAKE(zephlet_coap_send_response);
	coap_header_get_type_fake.return_val = COAP_TYPE_CON;
	coap_header_get_id_fake.custom_fake = request_mid;
	coap_packet_get_payload_fake.custom_fake = empty_request;
	coap_packet_parse_fake.return_val = -ENOTSUP;
	zephlet_coap_map_return_code_fake.return_val = COAP_RESPONSE_CODE_CONTENT;
	zephlet_coap_send_wire_fake.custom_fake = capture_reply;
	zephlet_coap_post_reset();
	set_uptime_ms(100);
}

static int replay(struct coap_packet *req)
{
	return zephlet_coap_post_replay(&resource, req, (struct sockaddr *)&peer, sizeof(peer));
}

static void dispatch(struct coap_packet *req, uint8_t body)
{
	struct zephlet_coap_op *op;
	const uint8_t *request_body;
	uint16_t request_len;

	zassert_equal(replay(req), 0, "fresh MID must reach admission");
	zassert_ok(zephlet_coap_post_begin(&resource, req, (struct sockaddr *)&peer, sizeof(peer),
					   &instance, &method, 0, &op, &request_body,
					   &request_len));
	zassert_not_null(op);
	zassert_equal(request_len, 0);
	zassert_ok(zephlet_coap_post_finish(&resource, req, (struct sockaddr *)&peer, sizeof(peer),
					    op, 0, &body, sizeof(body)));
	zassert_equal(zephlet_coap_send_response_fake.call_count, 0);
	zassert_equal(sent_body, body);
}

/* Feed parsed requests through the public frontend entry points. The option
 * bytes are Uri-Path zlet/t/i/r and an empty Block2 option (NUM=0, SZX=0). */
#define REQUEST(name, mid)                                                                         \
	uint8_t name##_data[] = {0x40, COAP_METHOD_POST,                                           \
				 0,    mid,                                                        \
				 0xb4, 'z',                                                        \
				 'l',  'e',                                                        \
				 't',  0x01,                                                       \
				 't',  0x01,                                                       \
				 'i',  0x01,                                                       \
				 'r',  0xc0};                                                      \
	struct coap_packet name = {.data = name##_data,                                            \
				   .hdr_len = COAP_FIXED_HEADER_SIZE,                              \
				   .opt_len = sizeof(name##_data) - COAP_FIXED_HEADER_SIZE,        \
				   .offset = sizeof(name##_data)}

ZTEST(coap_replay_unit, test_reclaim_uses_retirement_order_within_one_tick)
{
	REQUEST(oldest, 1);
	REQUEST(newer, 2);
	REQUEST(replacement, 3);

	/* One active slot plus a spare receipt. Complete both at the same
	 * uptime before admitting a request that has to reclaim one. */
	dispatch(&oldest, 10);
	dispatch(&newer, 20);
	uint32_t newer_etag = sent_reply.etag;

	dispatch(&replacement, 30);
	unsigned int sent = zephlet_coap_send_wire_fake.call_count;

	zassert_equal(replay(&oldest), 1);
	zassert_equal(zephlet_coap_send_wire_fake.call_count, sent,
		      "reclaimed MID must stay guarded without a response");
	zassert_equal(replay(&newer), 1);
	zassert_equal(zephlet_coap_send_wire_fake.call_count, sent + 1,
		      "the newer receipt must still be replayable");
	zassert_equal(sent_reply.mid, 2);
	zassert_equal(sent_reply.etag, newer_etag);
	zassert_equal(sent_body, 20);
}

ZTEST(coap_replay_unit, test_guard_expires_at_original_admission_deadline)
{
	REQUEST(req, 1);

	dispatch(&req, 10);
	uint32_t original_etag = sent_reply.etag;

	/* RFC 7252's default exchange lifetime is 247 seconds. The replay
	 * just before the deadline must not extend it. */
	set_uptime_ms(247099);
	zassert_equal(replay(&req), 1);
	zassert_equal(zephlet_coap_send_wire_fake.call_count, 2);
	zassert_equal(sent_reply.etag, original_etag);
	zassert_equal(sent_body, 10);

	set_uptime_ms(247100);
	dispatch(&req, 20);
	zassert_equal(zephlet_coap_send_wire_fake.call_count, 3);
	zassert_not_equal(sent_reply.etag, original_etag);
}

ZTEST_SUITE(coap_replay_unit, NULL, NULL, before, NULL, NULL);
