"""Block1-only uploads keep a sendable ordinary reply, not a Block2 result."""

import errno

import pytest
from aiocoap import (
    BAD_OPTION,
    BAD_REQUEST,
    CHANGED,
    CONTENT,
    REQUEST_ENTITY_INCOMPLETE,
    REQUEST_ENTITY_TOO_LARGE,
)

from test_block1_block2 import ECHO, RECORD, calls, continued, upload
from test_block2_state import block, check, connect, request, wire

pytestmark = pytest.mark.asyncio


@pytest.mark.parametrize("outcome", ["data", "empty", "handler_error", "decode_error"])
async def test_terminal_receipts_without_block2(dut, aiocoap_client, coap_endpoint, outcome):
    path = ECHO if outcome == "data" else RECORD
    data = (b"\xff" if outcome == "handler_error" else b"\x00") + bytes(range(1, 42))
    body = bytes((10, len(data))) + data
    if outcome == "decode_error":
        body = body[:-1]  # Promised 42 bytes; nanopb must not dispatch.
    with connect(coap_endpoint) as sock:
        check(wire(sock, request(1, block(0), path=ECHO)), BAD_OPTION, -errno.EINVAL)
        opening = upload(2, 0, body[:16], path=path)
        first = continued(sock, opening)
        continued(sock, upload(3, 1, body[16:32], path=path))
        calls(sock, 4, 0)
        final = upload(5, 2, body[32:], more=False, path=path)
        code = CONTENT if outcome == "data" else CHANGED if outcome == "empty" else BAD_REQUEST
        rc = -errno.EINVAL if code == BAD_REQUEST else 0
        terminal = check(wire(sock, final), code, rc)
        assert terminal.opt.block1 == (2, False, 0)
        assert terminal.opt.block2 is None
        assert terminal.payload == (body + b"\x10\x01" if outcome == "data" else b"")
        assert check(wire(sock, final), code, rc).wire_bytes == terminal.wire_bytes
        retry = upload(6, 2, body[32:], more=False, path=path)
        repeat = check(wire(sock, retry), code, rc)
        assert repeat.opt.block1 == terminal.opt.block1 and repeat.payload == terminal.payload
        assert check(wire(sock, retry), code, rc).wire_bytes == repeat.wire_bytes
        count = outcome != "decode_error"
        calls(sock, 7, count)

        # A fresh zero is a replacement. Late exact evidence still does not
        # republish, and a fresh old final cannot attach across a hole.
        continued(sock, upload(8, 0, body[:16], path=path))
        assert continued(sock, opening).wire_bytes == first.wire_bytes
        assert check(wire(sock, final), code, rc).wire_bytes == terminal.wire_bytes
        check(wire(sock, upload(9, 2, body[32:], more=False, path=path)),
              REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        calls(sock, 10, count)


async def test_unsendable_response_is_retained_size_error(dut, aiocoap_client, coap_endpoint):
    body = b"\x0a\xfa\x01" + bytes(range(250))
    with connect(coap_endpoint) as sock:
        for num in range(15):
            continued(sock, upload(1 + num, num, body[16 * num:16 * (num + 1)]))
        final = upload(16, 15, body[240:], more=False)
        result = check(wire(sock, final), REQUEST_ENTITY_TOO_LARGE, -errno.EMSGSIZE)
        assert result.opt.block1 == (15, False, 0)
        assert result.opt.block2 is None and not result.payload
        assert check(wire(sock, final), REQUEST_ENTITY_TOO_LARGE,
                     -errno.EMSGSIZE).wire_bytes == result.wire_bytes
        calls(sock, 17, 1)
