#include "zephlet_coap_send.h"

#include <errno.h>

#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#include "zephlet_coap_block2.h"
#include "zephlet_coap_consts.h"
#include "zephlet_coap_translate.h"

/* Cover the default Block2 preference and smaller replies without putting a
 * full receive-datagram-sized buffer on the CoAP server thread's stack. */
#define SMALL_PAYLOAD_SIZE 64U
#define SMALL_WIRE_SIZE                                                                            \
	MIN(CONFIG_COAP_SERVER_MESSAGE_SIZE, SMALL_PAYLOAD_SIZE + ZEPHLET_COAP_BLOCK_HEADROOM)

static int send_datagram(struct coap_resource *res, const struct coap_packet *req,
			 struct sockaddr *addr, socklen_t addr_len,
			 const struct zephlet_coap_reply *reply, const uint8_t *payload, size_t len,
			 uint8_t *buf, size_t capacity)
{
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t tkl = coap_header_get_token(req, token);
	uint8_t type =
		coap_header_get_type(req) == COAP_TYPE_CON ? COAP_TYPE_ACK : COAP_TYPE_NON_CON;
	struct coap_packet packet;

	if (capacity > UINT16_MAX || len > capacity) {
		return -EMSGSIZE;
	}
	int err = coap_packet_init(&packet, buf, (uint16_t)capacity, COAP_VERSION_1, type, tkl,
				   token, reply->code, reply->mid);

	if (err == 0 && reply->block) {
		err = coap_packet_append_option(&packet, COAP_OPTION_ETAG,
						(const uint8_t *)&reply->etag, sizeof(reply->etag));
	}
	if (err == 0 && len != 0) {
		err = coap_append_option_int(&packet, COAP_OPTION_CONTENT_FORMAT, reply->ct);
	}
	if (err == 0 && reply->busy) {
		err = coap_append_option_int(&packet, COAP_OPTION_MAX_AGE, 0);
	}
	if (err == 0 && reply->block) {
		err = coap_append_option_int(&packet, COAP_OPTION_BLOCK2, reply->block2);
	}
	if (err == 0 && reply->ack_upload) {
		err = coap_append_option_int(&packet, COAP_OPTION_BLOCK1, reply->block1);
	}
	if (err == 0 && reply->block) {
		err = coap_append_option_int(&packet, COAP_OPTION_SIZE2, reply->size2);
	}
	if (err == 0 && reply->hint_upload_limit) {
		err = coap_append_option_int(&packet, COAP_OPTION_SIZE1, reply->size1);
	}
	if (err == 0) {
		err = coap_append_option_int(&packet, ZEPHLET_COAP_OPT_ERRNO, (uint32_t)reply->rc);
	}
	if (err == 0 && len != 0) {
		err = coap_packet_append_payload_marker(&packet);
		if (err == 0) {
			err = coap_packet_append_payload(&packet, payload, (uint16_t)len);
		}
	}
	return err < 0 ? -EMSGSIZE : coap_resource_send(res, &packet, addr, addr_len, NULL);
}

static __noinline int send_small(struct coap_resource *res, const struct coap_packet *req,
				 struct sockaddr *addr, socklen_t addr_len,
				 const struct zephlet_coap_reply *reply, const uint8_t *payload,
				 size_t len)
{
	uint8_t buf[SMALL_WIRE_SIZE];

	return send_datagram(res, req, addr, addr_len, reply, payload, len, buf, sizeof(buf));
}

static __noinline int send_full(struct coap_resource *res, const struct coap_packet *req,
				struct sockaddr *addr, socklen_t addr_len,
				const struct zephlet_coap_reply *reply, const uint8_t *payload,
				size_t len)
{
	uint8_t buf[CONFIG_COAP_SERVER_MESSAGE_SIZE];

	return send_datagram(res, req, addr, addr_len, reply, payload, len, buf, sizeof(buf));
}

int zephlet_coap_send_wire(struct coap_resource *res, const struct coap_packet *req,
			   struct sockaddr *addr, socklen_t addr_len,
			   const struct zephlet_coap_reply *reply, const uint8_t *payload,
			   size_t len)
{
	if (len <= SMALL_PAYLOAD_SIZE && len + ZEPHLET_COAP_BLOCK_HEADROOM <= SMALL_WIRE_SIZE) {
		return send_small(res, req, addr, addr_len, reply, payload, len);
	}
	return send_full(res, req, addr, addr_len, reply, payload, len);
}

int zephlet_coap_send_error(struct coap_resource *res, struct coap_packet *req,
			    struct sockaddr *addr, socklen_t addr_len, int rc)
{
	const struct zephlet_coap_reply reply = {
		.code = zephlet_coap_map_return_code(rc, false),
		.rc = rc,
		.mid = coap_header_get_id(req),
	};

	return zephlet_coap_send_wire(res, req, addr, addr_len, &reply, NULL, 0);
}

int zephlet_coap_send_payload_ct(struct coap_resource *res, struct coap_packet *req,
				 struct sockaddr *addr, socklen_t addr_len, int rc, uint32_t ct_id,
				 const uint8_t *payload, size_t len)
{
	if (rc != 0 || len == 0U) {
		return zephlet_coap_send_error(res, req, addr, addr_len, rc);
	}

	struct zephlet_coap_reply reply = {
		.code = zephlet_coap_map_return_code(0, true),
		.ct = ct_id,
		.mid = coap_header_get_id(req),
	};
	int ret;

#if defined(CONFIG_ZEPHLETS_COAP_BLOCK2)
	if (coap_header_get_code(req) == COAP_METHOD_GET) {
		ret = zephlet_coap_block2_get(res, req, addr, addr_len, &reply, payload, len);
		if (ret != 0) {
			return ret > 0 ? 0 : ret;
		}
	}
#endif
	ret = zephlet_coap_send_wire(res, req, addr, addr_len, &reply, payload, len);
	if (ret == -EMSGSIZE) {
		return zephlet_coap_send_error(res, req, addr, addr_len, -EMSGSIZE);
	}
	return ret;
}

int zephlet_coap_send_response(struct coap_resource *res, struct coap_packet *req,
			       struct sockaddr *addr, socklen_t addr_len, int rc,
			       const uint8_t *payload, size_t len)
{
	return zephlet_coap_send_payload_ct(res, req, addr, addr_len, rc, ZEPHLET_COAP_CT_NANOPB,
					    payload, len);
}
