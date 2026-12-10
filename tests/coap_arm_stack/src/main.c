#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/coap.h>
#include <zephyr/net/socket.h>
#include <zephyr/ztest.h>

#include "zephlet_coap_consts.h"
#include "zlet_blob.h"

#define BLOCK_BYTES            16U
#define DATA_BYTES             97U
#define FINAL_BLOCK            ((DATA_BYTES + 2U) / BLOCK_BYTES)
#define NO_BLOCK               (-1)
#define BLOCK_VALUE(num, more) (((num) << 4) | ((more) ? BIT(3) : 0U) | COAP_BLOCK_16)

extern const k_tid_t coap_server_id;

static struct blob_config blob_cfg;
static struct blob_data blob_data;
ZEPHLET_NEW(blob, blob_inst, &blob_cfg, &blob_data, blob_init_fn);

static void exchange(int fd, uint16_t mid, const char *rpc, int block1, int block2,
		     const uint8_t *payload, uint16_t len, uint8_t code, int ack1, int reply2,
		     const uint8_t *expected, uint16_t expected_len)
{
	const char *const path[] = {"zlet", "blob", "blob_inst", rpc};
	uint8_t tx[96], rx[96];
	const uint8_t token = (uint8_t)mid;
	uint8_t response_token[COAP_TOKEN_MAX_LEN];
	struct coap_packet request, reply;
	struct zsock_pollfd fds = {.fd = fd, .events = ZSOCK_POLLIN};

	zassert_ok(coap_packet_init(&request, tx, sizeof(tx), COAP_VERSION_1, COAP_TYPE_CON,
				    sizeof(token), &token, COAP_METHOD_POST, mid));
	for (size_t i = 0; i < ARRAY_SIZE(path); i++) {
		zassert_ok(coap_packet_append_option(&request, COAP_OPTION_URI_PATH,
						     (const uint8_t *)path[i], strlen(path[i])));
	}
	zassert_ok(coap_append_option_int(&request, COAP_OPTION_CONTENT_FORMAT,
					  ZEPHLET_COAP_CT_NANOPB));
	if (block2 != NO_BLOCK) {
		zassert_ok(coap_append_option_int(&request, COAP_OPTION_BLOCK2, block2));
	}
	if (block1 != NO_BLOCK) {
		zassert_ok(coap_append_option_int(&request, COAP_OPTION_BLOCK1, block1));
	}
	if (len != 0) {
		zassert_ok(coap_packet_append_payload_marker(&request));
		zassert_ok(coap_packet_append_payload(&request, payload, len));
	}
	zassert_equal(zsock_send(fd, tx, request.offset, 0), request.offset, "MID %u", mid);
	zassert_equal(zsock_poll(&fds, 1, 700), 1, "no reply to MID %u", mid);
	zassert_true(fds.revents & ZSOCK_POLLIN, "socket error on MID %u", mid);
	int n = zsock_recv(fd, rx, sizeof(rx), 0);

	zassert_true(n > 0, "recv failed for MID %u", mid);
	zassert_ok(coap_packet_parse(&reply, rx, n, NULL, 0));
	zassert_equal(coap_header_get_id(&reply), mid);
	zassert_equal(coap_header_get_type(&reply), COAP_TYPE_ACK);
	zassert_equal(coap_header_get_token(&reply, response_token), sizeof(token));
	zassert_equal(response_token[0], token);
	zassert_equal(coap_header_get_code(&reply), code, "wrong code on MID %u", mid);
	int got1 = coap_get_option_int(&reply, COAP_OPTION_BLOCK1);
	int got2 = coap_get_option_int(&reply, COAP_OPTION_BLOCK2);

	zassert_equal(got1 < 0 ? NO_BLOCK : got1, ack1, "wrong Block1 on MID %u", mid);
	zassert_equal(got2 < 0 ? NO_BLOCK : got2, reply2, "wrong Block2 on MID %u", mid);
	uint16_t received_len;
	const uint8_t *received = coap_packet_get_payload(&reply, &received_len);

	zassert_equal(received_len, expected_len, "wrong payload length on MID %u", mid);
	if (expected_len != 0) {
		zassert_mem_equal(received, expected, expected_len, "wrong payload on MID %u", mid);
	}
}

ZTEST(coap_arm_stack, test_combined_rpc_fits_default_server_stack)
{
	struct net_sockaddr_in server = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(CONFIG_ZEPHLETS_COAP_PORT),
	};
	/* Runtime checks below also verify that QEMU actually used the 4 KiB stack. */
	BUILD_ASSERT(CONFIG_COAP_SERVER_STACK_SIZE == 4096);
	BUILD_ASSERT(IS_ENABLED(CONFIG_STACK_SENTINEL));

	uint8_t response[DATA_BYTES + 4U] = {0x0a, DATA_BYTES};
	const size_t upload_len = sizeof(response) - 2;

	for (size_t i = 0; i < DATA_BYTES; i++) {
		response[2 + i] = (uint8_t)(3U * i + 11U);
	}
	response[upload_len] = 0x10;
	response[upload_len + 1] = 1;

	/* Give the server thread a chance to start before sending the first CON. */
	k_sleep(K_MSEC(100));
	zassert_ok(net_addr_pton(NET_AF_INET, CONFIG_ZEPHLETS_COAP_ADDR, &server.sin_addr));
	int fd = zsock_socket(NET_AF_INET, NET_SOCK_DGRAM, NET_IPPROTO_UDP);

	zassert_true(fd >= 0);
	zassert_ok(zsock_connect(fd, (struct net_sockaddr *)&server, sizeof(server)));
	for (uint16_t i = 0; i < FINAL_BLOCK; i++) {
		int block1 = BLOCK_VALUE(i, true);

		exchange(fd, 1 + i, "echo", block1, NO_BLOCK, response + i * BLOCK_BYTES,
			 BLOCK_BYTES, COAP_RESPONSE_CODE_CONTINUE, block1, NO_BLOCK, NULL, 0);
	}

	const size_t end_offset = FINAL_BLOCK * BLOCK_BYTES;
	const int final = BLOCK_VALUE(FINAL_BLOCK, false);
	const uint16_t final_mid = FINAL_BLOCK + 1;
	const int first_slice = BLOCK_VALUE(0, true);

	/* Submit the final request, then replay its reply with both the same MID
	 * and a fresh MID before draining Block2. No send-failure wrapper. */
	for (uint16_t i = 0; i < 3; i++) {
		exchange(fd, final_mid + (i == 2), "echo", final, BLOCK_VALUE(0, false),
			 response + end_offset, upload_len - end_offset, COAP_RESPONSE_CODE_CONTENT,
			 final, first_slice, response, BLOCK_BYTES);
	}

	const uint16_t read_mid = final_mid + 2;

	for (uint16_t i = 1; i <= FINAL_BLOCK; i++) {
		const size_t offset = i * BLOCK_BYTES;

		exchange(fd, read_mid + i, "echo", NO_BLOCK, BLOCK_VALUE(i, false), NULL, 0,
			 COAP_RESPONSE_CODE_CONTENT, NO_BLOCK, BLOCK_VALUE(i, i < FINAL_BLOCK),
			 response + offset, MIN(BLOCK_BYTES, sizeof(response) - offset));
	}
	exchange(fd, read_mid + FINAL_BLOCK, "echo", NO_BLOCK, final, NULL, 0,
		 COAP_RESPONSE_CODE_CONTENT, NO_BLOCK, final, response + end_offset,
		 sizeof(response) - end_offset);

	const uint8_t count[] = {0x08, 0x01};

	exchange(fd, read_mid + FINAL_BLOCK + 1, "count", NO_BLOCK, NO_BLOCK, NULL, 0,
		 COAP_RESPONSE_CODE_CONTENT, NO_BLOCK, NO_BLOCK, count, sizeof(count));
	zassert_ok(zsock_close(fd));

	size_t unused;
	size_t total = coap_server_id->stack_info.size;

	zassert_equal(total, 4096);
	zassert_ok(k_thread_stack_space_get(coap_server_id, &unused));
	printk("CoAP server stack (%u-byte datagrams): %zu used, %zu free, %zu total\n",
	       CONFIG_COAP_SERVER_MESSAGE_SIZE, total - unused, unused, total);
	/* Guard some headroom on this fixture, not a bound for other RPCs. */
	zassert_true(unused >= 512, "CoAP server stack has less than 512 bytes free");
}

ZTEST_SUITE(coap_arm_stack, NULL, NULL, NULL, NULL, NULL);
