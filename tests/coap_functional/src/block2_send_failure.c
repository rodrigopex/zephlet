#include <errno.h>
#include <string.h>

#include <zephyr/net/coap_service.h>

int __real_coap_resource_send(const struct coap_resource *resource,
			      const struct coap_packet *packet, const struct sockaddr *addr,
			      socklen_t addr_len,
			      const struct coap_transmission_parameters *params);

int __wrap_coap_resource_send(const struct coap_resource *resource,
			      const struct coap_packet *packet, const struct sockaddr *addr,
			      socklen_t addr_len, const struct coap_transmission_parameters *params)
{
	static bool failed;
	uint8_t token[COAP_TOKEN_MAX_LEN];
	uint8_t len = coap_header_get_token(packet, token);

	if (!failed && len == 4 && memcmp(token, "fail", len) == 0) {
		failed = true;
		return -EIO;
	}
	return __real_coap_resource_send(resource, packet, addr, addr_len, params);
}
