#include "zephlet_coap_block2.h"

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include "zephlet_coap_consts.h"
#include "zephlet_coap_translate.h"

#define DATAGRAM    CONFIG_COAP_SERVER_MESSAGE_SIZE
#define REQUEST_TAG 292
#define KEY_CAP     128
#define GUARD_MS    247000
#define UNIT        UINT32_C(16)
#define UDP_BLOCK2                                                                                 \
	(IS_ENABLED(CONFIG_ZEPHLETS_COAP_BLOCK2) && !IS_ENABLED(CONFIG_ZEPHLETS_COAP_DTLS))
#define UDP_BLOCKWISE (IS_ENABLED(CONFIG_ZEPHLETS_COAP_BLOCK1) || UDP_BLOCK2)

struct block_option {
	uint32_t value;
	uint32_t offset;
	uint16_t size;
	bool present;
};

struct request_options {
	struct block_option upload;
	struct block_option download;
	uint32_t size1;
	uint16_t path_segments;
#if UDP_BLOCKWISE
	uint16_t key_len;
	uint8_t key[KEY_CAP];
	bool overflow;
#endif
};

/* The Zephyr callback receives a parsed datagram. Walk its entire option
 * region: the server's option vector and coap_find_options() can stop early. */
static bool read_field(const uint8_t **p, const uint8_t *end, uint32_t *value)
{
	if (*value < 13U) {
		return true;
	}
	if (*value == 13U && end - *p >= 1) {
		*value = 13U + **p;
		*p += 1;
		return true;
	}
	if (*value == 14U && end - *p >= 2) {
		*value = 269U + (uint32_t)sys_get_be16(*p);
		*p += 2;
		return true;
	}
	return false;
}

#if UDP_BLOCKWISE
static void key_append(struct request_options *opts, uint16_t number, const uint8_t *value,
		       uint16_t len)
{
	if (opts->overflow || len + 4U > sizeof(opts->key) - opts->key_len) {
		opts->overflow = true;
		return;
	}
	uint8_t *p = &opts->key[opts->key_len];

	sys_put_be16(number, p);
	sys_put_be16(len, &p[2]);
	/* The option header is part of the key even when its value is empty. */
	if (len != 0U) {
		(void)memcpy(&p[4], value, len);
	}
	opts->key_len = (uint16_t)(opts->key_len + len + 4U);
}
#endif

static uint32_t read_uint(const uint8_t *value, size_t len)
{
	uint32_t result = 0;

	for (size_t i = 0; i < len; i++) {
		result = (result << 8) | value[i];
	}
	return result;
}

/* Return an explicit wire code for an invalid option. Continue parsing after
 * a semantic error so a later block option still enrolls the rejection. */
static uint8_t parse_options(const struct coap_packet *req, struct request_options *opts, bool rpc)
{
	const uint8_t *p = req->data + req->hdr_len;
	const uint8_t *end = p + req->opt_len;
	uint32_t number = 0;
	uint8_t code = 0;

	while (p < end) {
		uint32_t delta = (uint32_t)*p >> 4U;
		uint32_t len = (uint32_t)*p & 0xfU;
		const uint8_t *value;
		bool repeat;
		unsigned int uint_limit = 0;

		p++;
		if (!read_field(&p, end, &delta)) {
			return COAP_RESPONSE_CODE_BAD_OPTION;
		}
		if (!read_field(&p, end, &len)) {
			return COAP_RESPONSE_CODE_BAD_OPTION;
		}
		if (delta > UINT16_MAX - number || len > (size_t)(end - p)) {
			return COAP_RESPONSE_CODE_BAD_OPTION;
		}
		repeat = delta == 0;
		number += delta;
		value = p;
		p += len;

		if (number == COAP_OPTION_BLOCK2 || (rpc && number == COAP_OPTION_BLOCK1)) {
			struct block_option *block =
				number == COAP_OPTION_BLOCK1 ? &opts->upload : &opts->download;

			block->present = true;
			if (repeat || len > 3U) {
				code = COAP_RESPONSE_CODE_BAD_OPTION;
				continue;
			}
			block->value = read_uint(value, len);
			uint32_t szx = block->value & UINT32_C(7);

			if (szx == UINT32_C(7)) {
				if (code == 0) {
					code = COAP_RESPONSE_CODE_BAD_REQUEST;
				}
				continue;
			}
			/* A 20-bit NUM times at most 1024 fits in uint32_t. */
			uint32_t wire_size = UNIT << szx;

			block->size = (uint16_t)wire_size;
			block->offset = (block->value >> 4U) * wire_size;
			continue;
		}
		if (!rpc) {
			continue;
		}
		switch (number) {
		case COAP_OPTION_SIZE1:
		case COAP_OPTION_SIZE2:
			if (repeat || len > 4) {
				code = COAP_RESPONSE_CODE_BAD_OPTION;
			} else if (number == COAP_OPTION_SIZE1) {
				opts->size1 = read_uint(value, len);
			}
			continue;
		case COAP_OPTION_URI_PORT:
		case COAP_OPTION_CONTENT_FORMAT:
		case COAP_OPTION_ACCEPT:
			uint_limit = 2;
			break;
		case COAP_OPTION_URI_HOST:
			if (repeat || len == 0 || len > 255) {
				code = COAP_RESPONSE_CODE_BAD_OPTION;
			}
			break;
		case COAP_OPTION_URI_PATH:
			opts->path_segments++;
			if (len != 0U && memchr(value, '\0', len) != NULL) {
				code = COAP_RESPONSE_CODE_BAD_OPTION;
			}
			break;
		case COAP_OPTION_URI_QUERY:
			break;
		case REQUEST_TAG:
			if (len > 8) {
				code = COAP_RESPONSE_CODE_BAD_OPTION;
			}
			break;
		default:
			if ((number & 1U) != 0) {
				code = COAP_RESPONSE_CODE_BAD_OPTION;
			}
			if ((number & 0x1eU) == 0x1cU) {
				continue;
			}
			break;
		}
		if (uint_limit != 0 && (repeat || len > uint_limit)) {
			code = COAP_RESPONSE_CODE_BAD_OPTION;
		}
#if UDP_BLOCKWISE
		if (uint_limit != 0) {
			/* Minimal big-endian integer, while retaining option presence. */
			while (len != 0 && *value == 0) {
				value++;
				len--;
			}
		}
		/* The option number and the bounded packet's option length fit uint16_t. */
		key_append(opts, (uint16_t)number, value, (uint16_t)len);
#endif
	}
	return code;
}

static uint16_t response_mid(const struct coap_packet *req)
{
	return coap_header_get_type(req) == COAP_TYPE_CON ? coap_header_get_id(req)
							  : coap_next_id();
}

static int reject(struct coap_resource *res, const struct coap_packet *req, struct sockaddr *addr,
		  socklen_t addr_len, uint8_t code, int rc)
{
	struct zephlet_coap_reply reply = {
		.code = code,
		.rc = rc,
		.mid = response_mid(req),
		.busy = code == COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE,
	};
	int ret = zephlet_coap_send_wire(res, req, addr, addr_len, &reply, NULL, 0);

	return ret < 0 ? ret : 1;
}

#if defined(CONFIG_ZEPHLETS_COAP_BLOCK2)
#define BLOCK_PREF CONFIG_ZEPHLETS_COAP_BLOCK2_SIZE
#define BLOCK_ROOM (DATAGRAM - ZEPHLET_COAP_BLOCK_HEADROOM)

BUILD_ASSERT(IS_POWER_OF_TWO(BLOCK_PREF) && BLOCK_PREF >= UNIT && BLOCK_PREF <= 1024,
	     "Block2 preference must be a standard UDP block size");
BUILD_ASSERT(BLOCK_ROOM >= UNIT && DATAGRAM <= UINT16_MAX,
	     "CoAP datagram must fit Block2 overhead plus at least 16 bytes");

static uint16_t slice_size(uint16_t requested)
{
	uint16_t size = requested != 0 ? MIN(requested, BLOCK_PREF) : BLOCK_PREF;

	while (size > BLOCK_ROOM) {
		size = (uint16_t)(size / 2U);
	}
	return size;
}

static void describe_slice(struct zephlet_coap_reply *reply, uint32_t len, uint32_t offset,
			   uint16_t size)
{
	reply->block = true;
	reply->size2 = len;
	reply->block2 = ((offset / size) << 4) | ((len - offset > size) ? BIT(3) : 0) |
			(uint32_t)coap_bytes_to_block_size(size);
}

int zephlet_coap_block2_get(struct coap_resource *res, struct coap_packet *req,
			    struct sockaddr *addr, socklen_t addr_len,
			    struct zephlet_coap_reply *reply, const uint8_t *payload, size_t len)
{
	struct request_options opts = {0};
	uint8_t invalid = parse_options(req, &opts, false);

	if (invalid != 0 || opts.download.offset >= len) {
		return reject(res, req, addr, addr_len,
			      invalid != 0 ? invalid : COAP_RESPONSE_CODE_BAD_OPTION, -EINVAL);
	}
	uint16_t size = slice_size(opts.download.size);

	if (opts.download.offset == 0 && len <= size) {
		return 0;
	}
#if SIZE_MAX > UINT32_MAX
	if (len > UINT32_MAX) {
		return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_REQUEST_TOO_LARGE,
			      -EMSGSIZE);
	}
#endif
	reply->etag = crc32_ieee(payload, len);
	describe_slice(reply, (uint32_t)len, opts.download.offset, size);
	int ret = zephlet_coap_send_wire(res, req, addr, addr_len, reply,
					 payload + opts.download.offset,
					 MIN(size, len - opts.download.offset));

	return ret < 0 ? ret : 1;
}
#endif

#if UDP_BLOCKWISE
#define ACTIVE   CONFIG_ZEPHLETS_COAP_BLOCK2_ENTRIES
#define GENERAL  CONFIG_ZEPHLETS_COAP_BLOCK2_READ_GUARDS
#define GUARDS   (GENERAL + CONFIG_ZEPHLETS_COAP_BLOCK2_START_GUARDS)
/* Keep room for exact replay of a completed operation while every active
 * slot is in use. Older completed receipts can be reclaimed; their MID
 * guards live separately. */
#define RECEIPTS (ACTIVE + 1)
#define IDLE_MS  CONFIG_ZEPHLETS_COAP_BLOCK2_LIFETIME_MS
#define ABS_MS   CONFIG_ZEPHLETS_COAP_BLOCK2_ABSOLUTE_MS
#if UDP_BLOCK2
#define BODY_CAP        CONFIG_ZEPHLETS_COAP_BLOCK2_MAX_SIZE
#define RESPONSE_BLOCKS DIV_ROUND_UP(BODY_CAP, UNIT)
#define SAVED_PAYLOAD   MIN(BLOCK_PREF, BLOCK_ROOM)
BUILD_ASSERT(GENERAL >= DIV_ROUND_UP(BODY_CAP, UNIT),
	     "Provision MID guards for one minimum-block walk and a read retry");
#else
#define RESPONSE_BLOCKS 1
/* Header, longest token, Content-Format, final Block1, errno=0, marker. */
#define SAVED_PAYLOAD   (DATAGRAM - (COAP_FIXED_HEADER_SIZE + COAP_TOKEN_MAX_LEN + 3 + 5 + 3 + 1))
#endif

#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
#define UPLOAD_CAP  CONFIG_ZEPHLETS_COAP_BLOCK1_MAX_SIZE
#define UPLOAD_PREF CONFIG_ZEPHLETS_COAP_BLOCK1_SIZE
BUILD_ASSERT(IS_POWER_OF_TWO(UPLOAD_PREF) && UPLOAD_PREF >= UNIT && UPLOAD_PREF <= 1024,
	     "Block1 preference must be a standard UDP block size");
BUILD_ASSERT(DATAGRAM >= ZEPHLET_COAP_BLOCK_HEADROOM + UNIT && DATAGRAM <= UINT16_MAX,
	     "CoAP datagram must fit block-wise overhead plus at least 16 bytes");
BUILD_ASSERT(GUARDS >= UPLOAD_CAP / UNIT + RESPONSE_BLOCKS + 3,
	     "Provision MID guards for one minimum-block walk, retries and a busy response");
#endif

struct endpoint {
	uint8_t ip[16];
	uint16_t family;
	uint16_t port;
	uint32_t scope;
};

BUILD_ASSERT(sizeof(((struct endpoint *)0)->scope) >=
		     sizeof(((struct net_sockaddr_in6 *)0)->sin6_scope_id),
	     "Peer normalization must preserve the socket API's zone ID width");

struct peer {
	int64_t expires[GUARDS];
	uint16_t mids[GUARDS];
	struct endpoint endpoint;
};

struct exchange {
	int64_t expires;
	uint16_t offset;
	uint16_t size;
	uint16_t response_mid;
	uint16_t len;
	uint8_t bytes[DATAGRAM];
};

struct bulk {
	struct exchange recent;
	bool used;
#if UDP_BLOCK2
	/* All slices start on a 16-byte boundary and end on one or at EOF.
	 * A byte per unit keeps random-read coverage independent of MID history. */
	bool sent[RESPONSE_BLOCKS];
#endif
	/* The active member is written before it is read. Dispatch consumes the
	 * upload before finish stores a split response in the same storage. */
	union {
#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
		uint8_t upload[UPLOAD_CAP];
#endif
#if UDP_BLOCK2
		uint8_t response[BODY_CAP];
#endif
	} body;
};

/* An initial POST enters REPLY directly or enters UPLOAD until the final
 * fragment. Once the reply is submitted in full, DRAINED holds replay
 * evidence without the bulk buffer. RETIRED is no longer eligible for
 * continuation lookup, but may still have exact replay evidence. */
enum op_state {
	OP_RETIRED,
	OP_UPLOAD,
	OP_REPLY,
	OP_DRAINED,
};

struct zephlet_coap_op {
	struct peer *peer;
	const struct zephlet *z;
	const struct zephlet_coap_method *method;
	struct bulk *bulk;
	struct zephlet_coap_reply reply;
	struct exchange terminal;
	struct exchange drain;
#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
	struct exchange first_upload;
	struct exchange retry;
	uint16_t uploaded;
	uint16_t served_end;
	uint16_t requested_download;
#endif
	struct exchange *pending;
	int64_t idle;
	int64_t absolute;
	uint64_t retirement_order;
	uint16_t key_len;
	uint16_t total;
	uint16_t remaining;
	uint8_t key[KEY_CAP];
	uint8_t saved[SAVED_PAYLOAD];
	enum op_state state;
	bool terminal_saved;
};

/* One local listener. Zephyr's coap_server_process holds its server lock
 * through the resource callback; stop takes that same lock. No second lock
 * around the synchronous publish or socket send. Reset only while stopped. */
static struct peer peers[CONFIG_ZEPHLETS_COAP_BLOCK2_PEERS];
static struct bulk bodies[ACTIVE];
static struct zephlet_coap_op receipts[RECEIPTS];
static uint64_t retirement_sequence;
#if UDP_BLOCK2
static uint32_t etag;
#endif

static bool normalize(const struct net_sockaddr *addr, net_socklen_t len, struct endpoint *out)
{
	if (len < sizeof(addr->sa_family)) {
		return false;
	}
	out->family = addr->sa_family;
	if (out->family == NET_AF_INET && len >= sizeof(struct net_sockaddr_in)) {
		const struct net_sockaddr_in *in = net_sin(addr);

		out->port = in->sin_port;
		(void)memcpy(out->ip, &in->sin_addr, sizeof(in->sin_addr));
		return true;
	}
	if (out->family == NET_AF_INET6 && len >= sizeof(struct net_sockaddr_in6)) {
		const struct net_sockaddr_in6 *in = net_sin6(addr);

		out->port = in->sin6_port;
		out->scope = in->sin6_scope_id;
		(void)memcpy(out->ip, &in->sin6_addr, sizeof(in->sin6_addr));
		return true;
	}
	return false;
}

static bool same_endpoint(const struct endpoint *a, const struct endpoint *b)
{
	return a->family == b->family && a->port == b->port && a->scope == b->scope &&
	       memcmp(a->ip, b->ip, sizeof(a->ip)) == 0;
}

static void release_bulk(struct zephlet_coap_op *op)
{
	if (op->bulk != NULL) {
		op->bulk->used = false;
		op->bulk = NULL;
	}
}

static bool is_active(const struct zephlet_coap_op *op)
{
	return op->state == OP_UPLOAD || op->state == OP_REPLY;
}

static void retire(struct zephlet_coap_op *op, enum op_state state)
{
	release_bulk(op);
	op->state = state;
	op->pending = NULL;
	/* Several operations can finish in one uptime tick. Order by completion,
	 * not time, so reuse still takes the oldest unexpired receipt. */
	op->retirement_order = ++retirement_sequence;
}

static void expire_operations(int64_t now)
{
	ARRAY_FOR_EACH_PTR(receipts, op) {
		if (is_active(op) && (now >= op->idle || now >= op->absolute)) {
			retire(op, OP_RETIRED);
		}
	}
}

static struct peer *lookup_peer(const struct endpoint *endpoint)
{
	ARRAY_FOR_EACH_PTR(peers, peer) {
		if (same_endpoint(&peer->endpoint, endpoint)) {
			return peer;
		}
	}
	return NULL;
}

static struct peer *claim_peer(const struct endpoint *endpoint, int64_t now)
{
	ARRAY_FOR_EACH_PTR(peers, peer) {
		bool used = false;

		for (size_t i = 0; i < GUARDS; i++) {
			if (peer->expires[i] > now) {
				used = true;
				break;
			}
		}
		if (!used) {
			/* Active lifetime is bounded by the opening MID's guard.
			 * Any remaining receipts on this row have expired too. */
			peer->endpoint = *endpoint;
			return peer;
		}
	}
	return NULL;
}

static bool reserve_guard(struct peer *peer, uint16_t mid, bool read, int64_t now)
{
	/* Reserved entries precede general ones, so starts spend them first. */
	size_t first = read ? GUARDS - GENERAL : 0;

	for (size_t i = first; i < GUARDS; i++) {
		if (peer->expires[i] <= now) {
			peer->mids[i] = mid;
			peer->expires[i] = now + GUARD_MS;
			return true;
		}
	}
	return false;
}

static bool track_request(struct peer **peer, const struct endpoint *endpoint,
			  const struct coap_packet *req, bool read, int64_t now)
{
	if (*peer == NULL) {
		*peer = claim_peer(endpoint, now);
	}
	if (*peer == NULL) {
		return false;
	}
	return reserve_guard(*peer, coap_header_get_id(req), read, now);
}

static size_t guard_index(const struct peer *peer, uint16_t mid, int64_t now)
{
	for (size_t i = 0; i < GUARDS; i++) {
		if (peer->mids[i] == mid && peer->expires[i] > now) {
			return i;
		}
	}
	return GUARDS;
}

#if UDP_BLOCK2
static void release_guard(struct peer *peer, uint16_t mid, int64_t now)
{
	size_t i = guard_index(peer, mid, now);

	if (i < GUARDS) {
		peer->expires[i] = 0;
	}
}
#endif

static void remember(struct exchange *x, const struct coap_packet *req, uint16_t offset,
		     uint16_t size, uint16_t mid, int64_t now)
{
	x->expires = now + GUARD_MS;
	x->offset = offset;
	x->size = size;
	x->response_mid = mid;
	x->len = req->offset;
	(void)memcpy(x->bytes, req->data, x->len);
}

static bool exact(const struct exchange *x, const struct coap_packet *req, int64_t now)
{
	return x->expires > now && x->len == req->offset &&
	       memcmp(x->bytes, req->data, x->len) == 0;
}

#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
static int send_continue(struct coap_resource *res, const struct coap_packet *req,
			 struct sockaddr *addr, socklen_t addr_len, uint32_t offset, uint16_t size,
			 uint16_t mid)
{
	struct zephlet_coap_reply reply = {
		.code = COAP_RESPONSE_CODE_CONTINUE,
		.mid = mid,
		.ack_upload = true,
		.block1 = ((offset / size) << 4) | BIT(3) |
			  (uint32_t)coap_bytes_to_block_size(MIN(size, UPLOAD_PREF)),
	};

	return zephlet_coap_send_wire(res, req, addr, addr_len, &reply, NULL, 0);
}
#endif

static int send_exchange(struct coap_resource *res, const struct coap_packet *req,
			 struct sockaddr *addr, socklen_t addr_len, struct zephlet_coap_op *op,
			 struct exchange *x)
{
	struct zephlet_coap_reply reply = op->reply;
	bool terminal = x == &op->terminal;
	bool saved = x == &op->drain;

#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
	if (x == &op->retry) {
		terminal = x->offset == 0;
		saved = !terminal && op->drain.expires != 0 && x->offset == op->drain.offset &&
			x->size == op->drain.size;
	}
#endif
	saved = saved || (terminal && op->terminal_saved);
	reply.ack_upload = reply.ack_upload && terminal;
	size_t count = op->total;
	const uint8_t *payload = op->saved;

	reply.mid = x->response_mid;
#if UDP_BLOCK2
	if (reply.block) {
		if (!saved && op->bulk == NULL) {
			reply = (struct zephlet_coap_reply){
				.mid = x->response_mid,
				.code = COAP_RESPONSE_CODE_INCOMPLETE,
				.rc = -ENODATA,
			};
			return zephlet_coap_send_wire(res, req, addr, addr_len, &reply, NULL, 0);
		}
		describe_slice(&reply, op->total, x->offset, x->size);
		count = MIN(x->size, op->total - x->offset);
		if (!saved) {
			payload = op->bulk->body.response + x->offset;
		}
	}
#else
	ARG_UNUSED(saved);
#endif
	int ret = zephlet_coap_send_wire(res, req, addr, addr_len, &reply, payload, count);

	/* A fresh-MID final may recover a pending terminal send, not a pending read. */
	if (op->state == OP_REPLY && ret >= 0 &&
	    (op->pending == x || (terminal && op->pending == &op->terminal))) {
		op->pending = NULL;
		if (op->bulk == NULL) {
			retire(op, OP_DRAINED);
		}
#if UDP_BLOCK2
		else {
			bool progress = false;

			for (size_t i = x->offset / UNIT; i < DIV_ROUND_UP(x->offset + count, UNIT);
			     i++) {
				if (!op->bulk->sent[i]) {
					op->bulk->sent[i] = true;
					op->remaining--;
					progress = true;
				}
			}
			if (progress) {
				op->idle = k_uptime_get() + IDLE_MS;
#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
				/* The slice cannot extend beyond op->total. */
				op->served_end = (uint16_t)(x->offset + count);
#endif
			}
			if (op->remaining == 0) {
				(void)memcpy(op->saved, payload, count);
				if (terminal) {
					op->terminal_saved = true;
				} else {
					op->drain = *x;
				}
				retire(op, OP_DRAINED);
			}
		}
#endif
	}
	return ret;
}

static int replay(struct coap_resource *res, const struct coap_packet *req, struct sockaddr *addr,
		  socklen_t addr_len, struct peer *peer, int64_t now)
{
	ARRAY_FOR_EACH_PTR(receipts, op) {
		if (op->peer != peer) {
			continue;
		}
		struct exchange *x = NULL;

#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
		if (exact(&op->first_upload, req, now)) {
			x = &op->first_upload;
		} else if (op->state == OP_UPLOAD && exact(&op->bulk->recent, req, now)) {
			x = &op->bulk->recent;
		}
		if (x != NULL) {
			int ret = send_continue(res, req, addr, addr_len, x->offset, x->size,
						x->response_mid);

			return ret < 0 ? ret : 1;
		}
		if (exact(&op->retry, req, now)) {
			x = &op->retry;
		}
#endif
		if (exact(&op->terminal, req, now)) {
			x = &op->terminal;
		} else if (exact(&op->drain, req, now)) {
			x = &op->drain;
		} else if (op->bulk != NULL && exact(&op->bulk->recent, req, now)) {
			x = &op->bulk->recent;
		}
		if (x != NULL) {
			int ret = send_exchange(res, req, addr, addr_len, op, x);

			return ret < 0 ? ret : 1;
		}
	}
	return 1;
}

static struct zephlet_coap_op *find_operation(struct peer *peer, const struct zephlet *z,
					      const struct zephlet_coap_method *method,
					      const struct request_options *opts, int64_t now)
{
	ARRAY_FOR_EACH_PTR(receipts, op) {
		bool retained_upload = op->state == OP_DRAINED && op->reply.ack_upload &&
				       op->terminal.expires > now;

		if ((is_active(op) || retained_upload) && op->peer == peer && op->z == z &&
		    op->method == method && op->key_len == opts->key_len &&
		    memcmp(op->key, opts->key, opts->key_len) == 0) {
			return op;
		}
	}
	return NULL;
}

static int64_t receipt_expiry(const struct zephlet_coap_op *op)
{
	int64_t expires = MAX(op->terminal.expires, op->drain.expires);

#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
	expires = MAX(expires, MAX(op->first_upload.expires, op->retry.expires));
#endif
	return expires;
}

static struct zephlet_coap_op *start(struct peer *peer, const struct zephlet *z,
				     const struct zephlet_coap_method *method,
				     const struct request_options *opts, int64_t now)
{
	struct zephlet_coap_op *pick = NULL;
	struct bulk *bulk = NULL;
	size_t active = 0;

	ARRAY_FOR_EACH_PTR(receipts, op) {
		if (is_active(op)) {
			active++;
		} else if (pick == NULL || receipt_expiry(op) <= now ||
			   (receipt_expiry(pick) > now &&
			    op->retirement_order < pick->retirement_order)) {
			pick = op;
		}
	}
	if (active == ACTIVE || pick == NULL) {
		return NULL;
	}
	ARRAY_FOR_EACH_PTR(bodies, body) {
		if (!body->used) {
			bulk = body;
			break;
		}
	}
	if (bulk == NULL) {
		return NULL;
	}
	bulk->used = true;
	bulk->recent.expires = 0;
#if UDP_BLOCK2
	(void)memset(bulk->sent, 0, sizeof(bulk->sent));
#endif
	(void)memset(pick, 0, sizeof(*pick));
	pick->peer = peer;
	pick->z = z;
	pick->method = method;
	pick->bulk = bulk;
	pick->state = OP_REPLY;
	pick->idle = now + IDLE_MS;
	pick->absolute = now + ABS_MS;
	pick->key_len = opts->key_len;
	(void)memcpy(pick->key, opts->key, opts->key_len);
	return pick;
}

static bool same_payload(struct exchange *x, const uint8_t *body, uint16_t len)
{
	/* The parser keeps a view of the exchange's mutable backing array.
	 * Compare the original payload in place; no copy or hash is needed. */
	struct coap_packet original;
	uint16_t original_len;

	if (coap_packet_parse(&original, x->bytes, x->len, NULL, 0) != 0) {
		return false;
	}
	const uint8_t *original_body = coap_packet_get_payload(&original, &original_len);

	return len == original_len && (len == 0 || memcmp(body, original_body, len) == 0);
}

#if UDP_BLOCK2
static int serve(struct coap_resource *res, struct coap_packet *req, struct sockaddr *addr,
		 socklen_t addr_len, struct zephlet_coap_op *op, const struct block_option *block,
		 int64_t now)
{
	uint16_t len;
	const uint8_t *body = coap_packet_get_payload(req, &len);

	if (op == NULL || op->state == OP_UPLOAD ||
	    (op->state == OP_DRAINED && !op->reply.ack_upload) ||
	    (len != 0 && (op->reply.ack_upload || !same_payload(&op->terminal, body, len)))) {
		return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_INCOMPLETE, -ENODATA);
	}
	if (block->offset >= op->total) {
		return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_BAD_OPTION, -EINVAL);
	}
	/* One failed positive submission can be retried exactly. Do not
	 * overwrite it with a fresh exchange while that retry is pending. */
	if (op->pending != NULL) {
		return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE,
			      -EBUSY);
	}
	/* The offset checks above bounded this by op->total. */
	uint16_t offset = (uint16_t)block->offset;
	uint16_t size = slice_size(block->size);
	uint16_t mid = response_mid(req);
	size_t end = MIN(block->offset + size, op->total);
#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
	if (op->reply.ack_upload && (op->state == OP_DRAINED || block->offset != op->served_end)) {
		const struct exchange *last =
			op->state == OP_DRAINED ? &op->drain
						: (op->bulk->recent.expires != 0 ? &op->bulk->recent
										 : &op->terminal);

		/* Combined transfers accept only the next byte or the last slice. */
		if (last->expires <= now || last->offset != block->offset || last->size != size) {
			return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_INCOMPLETE,
				      -ENODATA);
		}
		remember(&op->retry, req, offset, size, mid, now);
		int ret = send_exchange(res, req, addr, addr_len, op, &op->retry);

		return ret < 0 ? ret : 1;
	}
#endif
	struct exchange *x = &op->bulk->recent;

	for (size_t i = block->offset / UNIT; i < DIV_ROUND_UP(end, UNIT); i++) {
		if (!op->bulk->sent[i]) {
			remember(x, req, offset, size, mid, now);
			op->pending = x;
			int ret = send_exchange(res, req, addr, addr_len, op, x);

			return ret < 0 ? ret : 1;
		}
	}
	/* A reread cannot advance coverage. Even on send failure, leave the
	 * last progress receipt and pending state untouched. */
	struct zephlet_coap_reply reply = op->reply;

	reply.mid = mid;
	describe_slice(&reply, op->total, block->offset, size);
	int ret = zephlet_coap_send_wire(res, req, addr, addr_len, &reply,
					 op->bulk->body.response + block->offset,
					 end - block->offset);

	return ret < 0 ? ret : 1;
}
#endif /* UDP_BLOCK2 */

#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
static int reject_upload_size(struct coap_resource *res, const struct coap_packet *req,
			      struct sockaddr *addr, socklen_t addr_len, uint16_t limit)
{
	struct zephlet_coap_reply reply = {
		.code = COAP_RESPONSE_CODE_REQUEST_TOO_LARGE,
		.rc = -EMSGSIZE,
		.mid = response_mid(req),
		.hint_upload_limit = true,
		.size1 = limit,
	};
	int ret = zephlet_coap_send_wire(res, req, addr, addr_len, &reply, NULL, 0);

	return ret < 0 ? ret : 1;
}

static int retry_final(struct coap_resource *res, struct coap_packet *req, struct sockaddr *addr,
		       socklen_t addr_len, struct zephlet_coap_op *op,
		       const struct request_options *opts, const uint8_t *body, uint16_t len,
		       int64_t now)
{
	if (op == NULL || !op->reply.ack_upload || opts->upload.value != op->reply.block1 ||
	    opts->download.size != op->requested_download ||
	    !same_payload(&op->terminal, body, len)) {
		return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_INCOMPLETE, -ENODATA);
	}
	remember(&op->retry, req, 0, op->terminal.size, response_mid(req), now);
	int ret = send_exchange(res, req, addr, addr_len, op, &op->retry);

	return ret < 0 ? ret : 1;
}

static int append_upload(struct coap_resource *res, struct coap_packet *req, struct sockaddr *addr,
			 socklen_t addr_len, struct zephlet_coap_op *op,
			 const struct request_options *opts, const uint8_t **body, uint16_t *len,
			 int64_t now)
{
	const struct block_option *block = &opts->upload;
	/* The admission path checked the offset and length against the upload cap. */
	uint16_t offset = (uint16_t)block->offset;
	const struct exchange *last =
		op->bulk->recent.expires != 0 ? &op->bulk->recent : &op->first_upload;
	bool more = (block->value & BIT(3)) != 0;

	if (block->offset != op->uploaded) {
		/* The original bytes and geometry of the most recent progress
		 * are still available. This acknowledgment changes no state. */
		if (more && last->expires > now && block->offset == last->offset &&
		    block->size == last->size &&
		    memcmp(op->bulk->body.upload + block->offset, *body, *len) == 0) {
			int ret = send_continue(res, req, addr, addr_len, offset, block->size,
						response_mid(req));

			return ret < 0 ? ret : 1;
		}
		return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_INCOMPLETE, -ENODATA);
	}
	if (op->uploaded != 0 && block->size > MIN(last->size, UPLOAD_PREF)) {
		return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_BAD_OPTION, -EINVAL);
	}
	if (*len != 0) {
		(void)memcpy(op->bulk->body.upload + op->uploaded, *body, *len);
		op->uploaded = (uint16_t)(op->uploaded + *len);
		op->idle = now + IDLE_MS;
	}
	if (more) {
		struct exchange *accepted =
			block->offset == 0 ? &op->first_upload : &op->bulk->recent;

		op->state = OP_UPLOAD;
		remember(accepted, req, offset, block->size, response_mid(req), now);
		int ret = send_continue(res, req, addr, addr_len, accepted->offset, accepted->size,
					accepted->response_mid);

		return ret < 0 ? ret : 1;
	}
	op->state = OP_REPLY;
	op->bulk->recent.expires = 0;
	op->reply.ack_upload = true;
	op->reply.block1 = block->value;
	op->requested_download = opts->download.size;
	*body = op->bulk->body.upload;
	*len = op->uploaded;
	return 0;
}
#endif /* CONFIG_ZEPHLETS_COAP_BLOCK1 */
#endif /* UDP_BLOCKWISE */

void zephlet_coap_post_reset(void)
{
#if UDP_BLOCKWISE
	(void)memset(receipts, 0, sizeof(receipts));
	(void)memset(bodies, 0, sizeof(bodies));
	(void)memset(peers, 0, sizeof(peers));
	retirement_sequence = 0;
#endif
}

int zephlet_coap_post_replay(struct coap_resource *res, struct coap_packet *req,
			     struct sockaddr *addr, socklen_t addr_len)
{
#if UDP_BLOCKWISE
	struct endpoint endpoint = {0};

	if (!normalize(addr, addr_len, &endpoint) || req->offset > DATAGRAM) {
		return 1;
	}
	int64_t now = k_uptime_get();
	struct peer *peer = lookup_peer(&endpoint);

	if (peer != NULL && guard_index(peer, coap_header_get_id(req), now) < GUARDS) {
		expire_operations(now);
		return replay(res, req, addr, addr_len, peer, now);
	}
#endif
	return 0;
}

int zephlet_coap_post_begin(struct coap_resource *res, struct coap_packet *req,
			    struct sockaddr *addr, socklen_t addr_len, const struct zephlet *z,
			    const struct zephlet_coap_method *method, int route_error,
			    struct zephlet_coap_op **out, const uint8_t **body, uint16_t *body_len)
{
	struct request_options opts = {0};
	uint8_t invalid = parse_options(req, &opts, true);

	*out = NULL;
	*body = coap_packet_get_payload(req, body_len);
	if ((opts.upload.present && !IS_ENABLED(CONFIG_ZEPHLETS_COAP_BLOCK1)) ||
	    (opts.download.present && !UDP_BLOCK2) ||
	    (opts.upload.present && opts.download.offset != 0)) {
		invalid = COAP_RESPONSE_CODE_BAD_OPTION;
	}
	if (route_error == 0 && opts.path_segments != 4) {
		/* Route lookup may have filled its bounded Uri-Path vector. */
		route_error = -ENODEV;
	}
#if UDP_BLOCKWISE
	bool read = !opts.upload.present && opts.download.offset != 0;
	bool explicit_blocks = opts.upload.present || opts.download.present;
	bool enrolled = explicit_blocks;
#if UDP_BLOCK2
	enrolled = enrolled || (method != NULL && method->resp_max_size > slice_size(0));
#endif
	struct endpoint endpoint = {0};

	if (!normalize(addr, addr_len, &endpoint)) {
		return 1;
	}
	int64_t now = k_uptime_get();
	struct peer *peer = lookup_peer(&endpoint);

	expire_operations(now);
	struct zephlet_coap_op *op = peer != NULL && !opts.overflow && route_error == 0
					     ? find_operation(peer, z, method, &opts, now)
					     : NULL;

	/* Explicit block exchanges guard refusals too. Ordinary POSTs don't
	 * need a guard until they are ready to acquire a slot for dispatch. */
	if (explicit_blocks) {
		bool tracked = track_request(&peer, &endpoint, req, read, now);

		if (!tracked) {
			return 1;
		}
	}
	if (enrolled && opts.overflow) {
		invalid = COAP_RESPONSE_CODE_BAD_OPTION;
	}
#endif
	if (invalid != 0) {
		return reject(res, req, addr, addr_len, invalid, -EINVAL);
	}
#if UDP_BLOCK2
	if (read) {
		return serve(res, req, addr, addr_len, op, &opts.download, now);
	}
#endif
#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
	bool continuation = opts.upload.offset != 0;

	if (opts.upload.present) {
		bool more = (opts.upload.value & BIT(3)) != 0;

		if (*body_len > opts.upload.size || (more && *body_len != opts.upload.size)) {
			return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_BAD_REQUEST,
				      -EINVAL);
		}
		if (continuation && (op == NULL || op->state != OP_UPLOAD)) {
			return retry_final(res, req, addr, addr_len, op, &opts, *body, *body_len,
					   now);
		}
	}
#endif
	if (route_error != 0) {
		return reject(res, req, addr, addr_len,
			      zephlet_coap_map_return_code(route_error, false), route_error);
	}
#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
	if (opts.upload.present) {
		uint16_t limit = (uint16_t)MIN(UPLOAD_CAP, method->req_max_size);

		if ((!continuation && opts.size1 > limit) || opts.upload.offset > limit ||
		    *body_len > limit - opts.upload.offset) {
			return reject_upload_size(res, req, addr, addr_len, limit);
		}
	} else
#endif
		if (*body_len > method->req_max_size) {
		return reject(res, req, addr, addr_len, COAP_RESPONSE_CODE_REQUEST_TOO_LARGE,
			      -EMSGSIZE);
	}
#if UDP_BLOCKWISE
	/* Only an initial request can claim a slot. Hold the same operation
	 * from first upload bytes through dispatch and terminal delivery. */
#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
	if (continuation) {
		*out = op;
	} else
#endif
	{
		if (op != NULL && is_active(op)) {
			return reject(res, req, addr, addr_len,
				      COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE, -EBUSY);
		}
		if (enrolled) {
#if UDP_BLOCK2
			if (!explicit_blocks) {
				bool tracked = track_request(&peer, &endpoint, req, false, now);

				if (!tracked) {
					return 1;
				}
			}
#endif
			*out = start(peer, z, method, &opts, now);
			if (*out == NULL) {
#if UDP_BLOCK2
				if (!explicit_blocks) {
					release_guard(peer, coap_header_get_id(req), now);
				}
#endif
				return reject(res, req, addr, addr_len,
					      COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE, -EBUSY);
			}
		}
		if (op != NULL && op != *out) {
			/* End logical lookup only, not any exact evidence. */
			op->state = OP_RETIRED;
		}
	}
	if (*out != NULL) {
		op = *out;
#ifdef CONFIG_ZEPHLETS_COAP_BLOCK1
		if (opts.upload.present) {
			int ret = append_upload(res, req, addr, addr_len, op, &opts, body, body_len,
						now);

			if (ret != 0) {
				return ret;
			}
		}
#endif
		uint16_t size = SAVED_PAYLOAD;

#if UDP_BLOCK2
		size = slice_size(opts.download.size);
		op->reply.block = opts.download.present;
#endif
		remember(&op->terminal, req, 0, size, response_mid(req), now);
	}
#endif
	return 0;
}

int zephlet_coap_post_finish(struct coap_resource *res, struct coap_packet *req,
			     struct sockaddr *addr, socklen_t addr_len, struct zephlet_coap_op *op,
			     int rc, const uint8_t *payload, size_t len)
{
#if UDP_BLOCKWISE
	if (op != NULL) {
#if UDP_BLOCK2
		bool split = rc == 0 && len > op->terminal.size;

		if (!split && !op->reply.block && !op->reply.ack_upload) {
			/* An ordinary POST reserved capacity in case its reply split.
			 * Keep no replay state: use the ordinary RPC send path. */
			int64_t now = k_uptime_get();

			release_guard(op->peer, coap_header_get_id(req), now);
			op->terminal.expires = 0;
			retire(op, OP_RETIRED);
			return zephlet_coap_send_response(res, req, addr, addr_len, rc, payload,
							  len);
		}
		if (split && len > BODY_CAP) {
			rc = -EMSGSIZE;
		}
#else
		if (rc == 0 && len > SAVED_PAYLOAD) {
			rc = -EMSGSIZE;
		}
#endif
		if (rc != 0) {
			len = 0;
		}
		/* A retained reply fits the configured body or saved-reply limit. */
		op->total = (uint16_t)len;
		op->reply.code = zephlet_coap_map_return_code(rc, len != 0);
		op->reply.rc = rc;
		op->reply.ct = ZEPHLET_COAP_CT_NANOPB;
		op->reply.busy = op->reply.code == COAP_RESPONSE_CODE_SERVICE_UNAVAILABLE;
#if UDP_BLOCK2
		op->reply.block = len != 0 && (op->reply.block || split);
		if (op->reply.block) {
			op->reply.etag = ++etag;
		}
		if (op->reply.block && split) {
			op->remaining = (uint16_t)DIV_ROUND_UP(len, UNIT);
			(void)memcpy(op->bulk->body.response, payload, len);
		} else
#endif
		{
			if (len != 0) {
				(void)memcpy(op->saved, payload, len);
			}
			op->terminal_saved = true;
			release_bulk(op);
		}
		op->pending = &op->terminal;
		if (!op->reply.ack_upload) {
			/* A whole POST has no upload progress timer. */
			op->idle = k_uptime_get() + IDLE_MS;
		}
		return send_exchange(res, req, addr, addr_len, op, &op->terminal);
	}
#endif
	return zephlet_coap_send_response(res, req, addr, addr_len, rc, payload, len);
}
