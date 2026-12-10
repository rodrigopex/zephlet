"""Generic bidirectional block-wise RPCs on the real UDP frontend (one slot)."""

import asyncio
import errno

import pytest
from aiocoap import (
    BAD_OPTION,
    BAD_REQUEST,
    CHANGED,
    CONTINUE,
    POST,
    REQUEST_ENTITY_INCOMPLETE,
    REQUEST_ENTITY_TOO_LARGE,
    SERVICE_UNAVAILABLE,
    Message,
)
from aiocoap.optiontypes import OpaqueOption
from aiocoap.numbers.optionnumbers import OptionNumber

from test_block2_state import block, check, connect, request, wire

ROOT = ("zlet", "blob", "blob_inst")
ECHO = (*ROOT, "echo")
COUNT = (*ROOT, "count")
RECORD = (*ROOT, "record")

pytestmark = pytest.mark.asyncio


def upload(mid, num, payload, *, more=True, szx=0, download=None, path=ECHO, **kw):
    m = request(mid, download, payload, path=path, **kw)
    m.opt.block1 = (num, more, szx)
    return m


def continued(sock, req, szx=0):
    reply = check(wire(sock, req), CONTINUE)
    assert reply.opt.block1 == (req.opt.block1.block_number, True, szx)
    assert reply.opt.block2 is None and not reply.payload
    return reply


def calls(sock, mid, count):
    res = wire(sock, request(mid, path=COUNT))
    if count == 0:
        assert not check(res, CHANGED).payload
    else:
        assert check(res).payload == bytes((8, count))


@pytest.mark.parametrize("logical_first", [False, True])
async def test_combined_single_slot_and_receipts(dut, aiocoap_client, coap_endpoint, logical_first):
    tag = (b"", b"alpha", b"beta")
    data = bytes((i * 3 + 11) % 256 for i in range(97))
    body = bytes((10, len(data))) + data
    encoded = body + b"\x10\x01"
    with connect(coap_endpoint) as sock:
        # Exercise both a 16-byte walk and a 64 -> 16 upload downshift.
        first_size = 64 if logical_first else 16
        start = upload(1, 0, body[:first_size], szx=2 if logical_first else 0,
                       tags=tag, download=block(0, 2))
        start.opt.size1 = len(body)
        opening = continued(sock, start)
        assert continued(sock, start).wire_bytes == opening.wire_bytes
        busy = upload(2, 0, body[:16], tags=(b"other",))
        assert check(wire(sock, busy), SERVICE_UNAVAILABLE, -errno.EBUSY).opt.max_age == 0
        check(wire(sock, upload(3, 0, body[:16], tags=tag)), SERVICE_UNAVAILABLE, -errno.EBUSY)
        calls(sock, 4, 0)

        # An ACK advertising SZX=0 after accepting 64 bytes requires NUM=4.
        num = first_size // 16
        wrong_tag = upload(5, num, body[first_size:first_size + 16], tags=tag[::-1])
        check(wire(sock, wrong_tag), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        for n in range(num, 6):
            continued(sock, upload(100 + n, n, body[16 * n:16 * (n + 1)], tags=tag))
        final = upload(8, 6, body[96:], more=False, tags=tag, token=b"fail", download=block(0))
        logical = upload(9, 6, body[96:], more=False, tags=tag, download=block(0))
        wire(sock, final, drop=True)  # First submission fails in the fixture's send wrapper.
        calls(sock, 10, 1)
        check(wire(sock, upload(11, 0, body[:16], tags=(b"other",))),
              SERVICE_UNAVAILABLE, -errno.EBUSY)
        reqs = (logical, final) if logical_first else (final, logical)
        first, second = (check(wire(sock, req)) for req in reqs)
        for reply in (first, second):
            assert reply.payload == encoded[:16]
            assert reply.opt.block1 == (6, False, 0)
            assert reply.opt.block2 == (0, True, 0)
            assert reply.opt.size2 == len(encoded)
        assert first.opt.etag == second.opt.etag
        assert check(wire(sock, reqs[0])).wire_bytes == first.wire_bytes
        conflict = upload(12, 6, b"bad", more=False, tags=tag, download=block(0))
        check(wire(sock, conflict), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        final.payload = b"bad"
        wire(sock, final, drop=True)
        final.payload = body[96:]

        gap = request(13, block(2), path=ECHO, tags=tag)
        check(wire(sock, gap), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        past_end = request(14, block(7), path=ECHO, tags=tag)
        check(wire(sock, past_end), BAD_OPTION, -errno.EINVAL)
        for num in range(1, 7):
            read = request(20 + num, block(num), path=ECHO, tags=tag)
            reply = check(wire(sock, read))
            assert reply.opt.block1 is None
            assert reply.opt.block2 == (num, num < 6, 0)
            assert reply.opt.etag == first.opt.etag and reply.opt.size2 == len(encoded)
            assert reply.payload == encoded[num * 16:(num + 1) * 16]
        # Treat the previous last slice as lost at the client after successful
        # submission. The whole body is gone; exact and logical retries use its receipt.
        assert check(wire(sock, read)).wire_bytes == reply.wire_bytes
        assert check(wire(sock, request(27, block(6), path=ECHO, tags=tag))).payload == encoded[96:]
        wire(sock, busy, drop=True)
        calls(sock, 28, 1)
        continued(sock, upload(29, 0, body[:16], tags=tag))
        check(wire(sock, final), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        assert continued(sock, start).wire_bytes == opening.wire_bytes
        calls(sock, 30, 1)


async def test_managed_aiocoap_upload_and_download(dut, aiocoap_client, coap_endpoint):
    host, port = coap_endpoint
    data = bytes(range(51))
    body = bytes((10, len(data))) + data
    req = Message(code=POST, uri=f"coap://{host}:{port}/{'/'.join(ECHO)}", payload=body)
    req.opt.content_format = 65001
    req.opt.request_tag = (b"managed",)
    await aiocoap_client.find_remote_and_interface(req)
    req.remote.maximum_block_size_exp = 0
    response = await asyncio.wait_for(aiocoap_client.request(req).response, timeout=4)
    assert check(response).payload == body + b"\x10\x01"
    with connect(coap_endpoint) as sock:
        calls(sock, 40, 1)


async def test_fitting_final_upload_reply_preserves_ack_and_replay(dut, aiocoap_client, coap_endpoint):
    body = b"\x0a\x12" + bytes(range(18))
    with connect(coap_endpoint) as sock:
        continued(sock, upload(1, 0, body[:16], path=RECORD))
        final = upload(2, 1, body[16:], more=False, path=RECORD)
        reply = check(wire(sock, final), CHANGED)
        assert reply.opt.block1 == (1, False, 0)
        assert reply.opt.block2 is None and not reply.payload
        assert check(wire(sock, final), CHANGED).wire_bytes == reply.wire_bytes
        calls(sock, 3, 1)


@pytest.mark.parametrize("use_block1", [True, False], ids=["upload", "ordinary"])
async def test_restart_reclaims_its_own_completed_upload_receipt(
    dut, aiocoap_client, coap_endpoint, use_block1
):
    body = b"\x0a\x12" + bytes(range(18))
    with connect(coap_endpoint) as sock:
        for mid, tag, count in ((1, b"a", 1), (4, b"b", 2)):
            continued(sock, upload(mid, 0, body[:16], tags=(tag,)))
            final = upload(mid + 1, 1, body[16:], more=False, tags=(tag,))
            assert check(wire(sock, final)).payload == body[:16]
            drain = request(mid + 2, block(1), path=ECHO, tags=(tag,))
            assert check(wire(sock, drain)).payload == body[16:] + bytes((16, count))

        # Both receipt entries are occupied; tag a reuses its own oldest receipt.
        if use_block1:
            continued(sock, upload(7, 0, body[:16], tags=(b"a",)))
            restart = upload(8, 1, body[16:], more=False, tags=(b"a",))
        else:
            restart = request(8, payload=body, path=ECHO, tags=(b"a",))
        first = check(wire(sock, restart))
        assert first.opt.block2 == (0, True, 0) and first.payload == body[:16]
        last = request(9, block(1), path=ECHO, tags=(b"a",))
        assert check(wire(sock, last)).payload == body[16:] + b"\x10\x03"
        continued(sock, upload(10, 0, body[:16], tags=(b"c",)))
        calls(sock, 11, 3)


async def test_truncated_datagram_cannot_finish_an_upload(dut, aiocoap_client, coap_endpoint):
    body = b"\x0a\x12" + bytes(range(18))
    with connect(coap_endpoint) as sock:
        continued(sock, upload(1, 0, body[:16]))
        final = upload(2, 1, body[16:], more=False)
        # Fill the 256-byte receive buffer with a complete valid final plus
        # elective NoCacheKey options. Without MSG_TRUNC, the extra byte
        # disappears and the truncated datagram would publish the RPC.
        padding = OptionNumber(92)
        final.opt.add_option(OpaqueOption(padding, b""))
        while (room := 256 - len(final.encode())) > 0:
            final.opt.add_option(OpaqueOption(padding, b"x" * min(12, room - 1)))
        assert len(final.encode()) == 256
        sock.send(final.encode() + b"x")
        rejection = Message.decode(sock.recv(1200))
        assert (rejection.mid, rejection.token) == (final.mid, final.token)
        assert rejection.code == REQUEST_ENTITY_TOO_LARGE and rejection.opt.size1 == 256
        calls(sock, 3, 0)
        check(wire(sock, final))
        calls(sock, 4, 1)


async def test_upload_bounds_and_prefix_preservation(dut, aiocoap_client, coap_endpoint):
    body = b"\x0a\x7e" + bytes(range(126))  # Exactly the configured 128-byte cap.
    with connect(coap_endpoint) as sock:
        too_large = upload(1, 0, body[:16])
        too_large.opt.size1 = len(body) + 1
        assert check(wire(sock, too_large), REQUEST_ENTITY_TOO_LARGE, -errno.EMSGSIZE).opt.size1 == 128
        tiny = upload(2, 0, b"\x08\x01", more=False, path=(*ROOT, "read_for"))
        tiny.opt.size1 = 7
        assert check(wire(sock, tiny), REQUEST_ENTITY_TOO_LARGE, -errno.EMSGSIZE).opt.size1 == 6
        empty = upload(3, 0, b"\x01", more=False, path=COUNT)
        assert check(wire(sock, empty), REQUEST_ENTITY_TOO_LARGE, -errno.EMSGSIZE).opt.size1 == 0

        bad = upload(4, 0, body[:15])
        check(wire(sock, bad), BAD_REQUEST, -errno.EINVAL)
        # This is a valid protobuf, so decode cannot mask a missing size check.
        valid_oversized_final = b"\x0a\x0f" + bytes(range(15))
        check(wire(sock, upload(5, 0, valid_oversized_final, more=False)), BAD_REQUEST,
              -errno.EINVAL)
        check(wire(sock, upload(6, 0, body[:16], szx=7)), BAD_REQUEST, -errno.EINVAL)
        check(wire(sock, upload(7, 0, body[:16], download=block(1))), BAD_OPTION, -errno.EINVAL)
        duplicate = upload(8, 0, body[:16])
        duplicate.opt.add_option(OpaqueOption(OptionNumber.BLOCK1, b"\x08"))
        check(wire(sock, duplicate), BAD_OPTION, -errno.EINVAL)
        unknown_critical = upload(9, 0, body[:16])
        unknown_critical.opt.add_option(OpaqueOption(OptionNumber(97), b""))
        check(wire(sock, unknown_critical), BAD_OPTION, -errno.EINVAL)

        continued(sock, upload(10, 0, body[:16]))
        check(wire(sock, upload(11, 2, body[32:48])), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        continued(sock, upload(12, 1, body[16:32]))
        check(wire(sock, upload(13, 1, b"x" * 16)), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        continued(sock, upload(14, 1, body[16:32]))
        check(wire(sock, upload(15, 1, body[32:64], szx=1)), BAD_OPTION, -errno.EINVAL)
        for num in range(2, 8):
            req = upload(20 + num, num, body[num * 16:(num + 1) * 16])
            req.opt.size1 = 200  # Later estimates are not part of identity or completion.
            continued(sock, req)
        assert check(wire(sock, upload(29, 8, b"x", more=False)), REQUEST_ENTITY_TOO_LARGE,
                     -errno.EMSGSIZE).opt.size1 == 128
        assert check(wire(sock, upload(43, 9, b"", more=False)), REQUEST_ENTITY_TOO_LARGE,
                     -errno.EMSGSIZE).opt.size1 == 128
        calls(sock, 30, 0)
        final = upload(31, 8, b"", more=False)
        assert check(wire(sock, final)).opt.block1 == (8, False, 0)
        assert b"".join(check(wire(sock, request(32 + n, block(n), path=ECHO))).payload
                        for n in range(1, 9)) == (body + b"\x10\x01")[16:]
        calls(sock, 42, 1)


async def test_upload_progress_uses_idle_and_absolute_deadlines(dut, aiocoap_client, coap_endpoint):
    body = b"\x0a\x7e" + bytes(range(126))
    with connect(coap_endpoint) as sock:
        start = upload(1, 0, body[:16])
        continued(sock, start)
        for n in range(1, 6):
            await asyncio.sleep(0.55)
            continued(sock, upload(n + 1, n, body[n * 16:(n + 1) * 16]))
        await asyncio.sleep(0.60)
        check(wire(sock, upload(7, 6, body[96:112])), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        continued(sock, start)  # Replay acknowledges old bytes, never reopens the operation.
        continued(sock, upload(8, 0, body[:16]))
        await asyncio.sleep(0.55)
        recent = upload(9, 1, body[16:32])
        continued(sock, recent)
        await asyncio.sleep(0.60)
        continued(sock, recent)
        continued(sock, upload(10, 1, body[16:32]))
        await asyncio.sleep(0.55)
        check(wire(sock, upload(11, 2, body[32:48])), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        calls(sock, 12, 0)
