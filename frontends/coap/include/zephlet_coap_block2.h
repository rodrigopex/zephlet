#ifndef ZEPHLET_FRONTENDS_COAP_BLOCK2_H
#define ZEPHLET_FRONTENDS_COAP_BLOCK2_H

#include "zephlet_coap_send.h"
#include "zephlet_coap_types.h"

struct zephlet;
struct zephlet_coap_op;

/**
 * @brief Check for a guarded POST exchange before resolving the RPC.
 *
 * @retval 0 Continue with routing and admission.
 * @retval 1 The request was replayed or silently dropped.
 * @retval <0 Sending the replay failed.
 */
int zephlet_coap_post_replay(struct coap_resource *res, struct coap_packet *req,
			     struct sockaddr *addr, socklen_t addr_len);

/**
 * @brief Validate a routed POST and either answer it or prepare dispatch.
 *
 * On success, @p body and @p body_len describe the validated ordinary or
 * assembled request. The body is borrowed until `zephlet_coap_post_finish()`;
 * do not retain it. @p op may be NULL for an ordinary RPC.
 *
 * @retval 0 Dispatch the RPC and call `zephlet_coap_post_finish()` on every exit,
 *           including decode and dispatch errors.
 * @retval 1 A protocol response was sent or the request was silently dropped.
 * @retval <0 Sending the protocol response failed.
 */
int zephlet_coap_post_begin(struct coap_resource *res, struct coap_packet *req,
			    struct sockaddr *addr, socklen_t addr_len, const struct zephlet *z,
			    const struct zephlet_coap_method *method, int route_error,
			    struct zephlet_coap_op **op, const uint8_t **body, uint16_t *body_len);

/**
 * @brief Publish the terminal RPC outcome to the wire and retain required replay data.
 *
 * Pass the @p op returned by `zephlet_coap_post_begin()`. The function does
 * not retain @p payload itself; it copies any bytes needed for later replies.
 *
 * @return The send result: nonnegative on submission, or negative errno on failure.
 */
int zephlet_coap_post_finish(struct coap_resource *res, struct coap_packet *req,
			     struct sockaddr *addr, socklen_t addr_len, struct zephlet_coap_op *op,
			     int rc, const uint8_t *payload, size_t len);

/** @brief Discard all operation and replay state while the listener is stopped. */
void zephlet_coap_post_reset(void);

/**
 * @brief Serve a slice of a stateless discovery response.
 *
 * @retval 0 Send the complete response without Block2.
 * @retval 1 A block or protocol error response was sent.
 * @retval <0 Sending the response failed.
 */
int zephlet_coap_block2_get(struct coap_resource *res, struct coap_packet *req,
			    struct sockaddr *addr, socklen_t addr_len,
			    struct zephlet_coap_reply *reply, const uint8_t *payload, size_t len);

#endif
