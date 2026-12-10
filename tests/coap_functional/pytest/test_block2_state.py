"""Exercise exact exchange identity on a real UDP socket with A=1."""

import asyncio
import errno
import socket
from contextlib import ExitStack, closing

import pytest
from aiocoap import (
    BAD_OPTION,
    BAD_REQUEST,
    CON,
    CONTENT,
    NON,
    POST,
    REQUEST_ENTITY_INCOMPLETE,
    REQUEST_ENTITY_TOO_LARGE,
    SERVICE_UNAVAILABLE,
    Message,
)
from aiocoap.numbers.optionnumbers import OptionNumber
from aiocoap.optiontypes import OpaqueOption

READ = ("zlet", "blob", "blob_inst", "read_for")
FITTING = ("zlet", "blob", "blob_inst", "get_config")
COUNT = ("zlet", "blob", "blob_inst", "count")
ERRNO = OptionNumber(65052)

pytestmark = pytest.mark.asyncio


def request(mid, block=None, payload=b"", *, path=READ, tags=(), token=None, non=False):
    m = Message(code=POST, payload=payload)
    m.mid = mid
    m.mtype = NON if non else CON
    m.token = mid.to_bytes(2, "big") if token is None else token
    m.opt.uri_path = path
    m.opt.block2 = block
    m.opt.request_tag = tags
    m.opt.content_format = 65001
    return m


def block(num, szx=0):
    return (num, False, szx)


def connect(endpoint, family=socket.AF_INET):
    s = socket.socket(family, socket.SOCK_DGRAM)
    s.settimeout(0.5)
    s.connect(endpoint)
    return closing(s)


def wire(sock, req, *, drop=False):
    sock.send(req.encode())
    if drop:
        old = sock.gettimeout()
        sock.settimeout(0.08)
        try:
            with pytest.raises(socket.timeout):
                sock.recv(1200)
        finally:
            sock.settimeout(old)
        return None
    raw = sock.recv(1200)
    resp = Message.decode(raw)
    resp.wire_bytes = raw
    assert resp.token == req.token
    if req.mtype == CON:
        assert resp.mid == req.mid
    return resp


def check(resp, code=CONTENT, rc=0):
    assert resp.code == code
    (option,) = resp.opt.get_option(ERRNO)
    assert int.from_bytes(option.value, "big", signed=rc < 0) == rc
    return resp


def encoded(size, calls):
    return bytes((10, size)) + bytes(range(size)) + bytes((16, calls))


async def test_random_reads_drain_after_coverage_and_retry_exact(dut, aiocoap_client, coap_endpoint):
    """Real nonempty POST, new MID/token and empty continuation, wire downshift."""
    body = encoded(119, 1)
    tag = (b"", b"alpha", b"beta")
    start = request(10, block(0, 2), b"\x08\x77", tags=tag)
    # Size estimates may change or disappear without changing the operation.
    start.opt.size1 = 2
    with connect(coap_endpoint) as s:
        first = check(wire(s, start))
        assert first.payload == body[:64]
        assert check(wire(s, start)).wire_bytes == first.wire_bytes

        # Highest-offset slice is not drain. Downshift retains byte positions.
        highest = request(21, block(7), tags=tag)
        top = check(wire(s, highest))
        assert top.payload == body[112:]
        assert not top.opt.block2.more
        reread = check(wire(s, request(22, block(7), tags=tag)))
        assert reread.payload == top.payload
        assert reread.opt.block2 == top.opt.block2
        busy = request(30, block(0), b"\x08\x78", tags=(b"other",))
        assert check(wire(s, busy), SERVICE_UNAVAILABLE, -errno.EBUSY).opt.max_age == 0
        check(wire(s, request(31, path=FITTING)))
        check(wire(s, request(32, block(4), tags=tag[::-1])), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        check(wire(s, request(23, block(4), tags=tag[1:])), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        check(wire(s, request(33, block(8), tags=tag)), BAD_OPTION, -errno.EINVAL)
        check(wire(s, request(34, block(4), b"\x08\x78", tags=tag)), REQUEST_ENTITY_INCOMPLETE,
              -errno.ENODATA)

        # Request NUM=1/SZX=3 means byte 128, even though the server caps at 64.
        check(wire(s, request(35, block(1, 3), tags=tag)), BAD_OPTION, -errno.EINVAL)
        old_read = request(36, block(4), b"\x08\x77", tags=tag)
        old_read.opt.size2 = 99
        assert check(wire(s, old_read)).payload == body[64:80]
        assert check(wire(s, request(37, block(5), tags=tag))).payload == body[80:96]
        last = request(38, block(6), tags=tag)
        drain = check(wire(s, last))
        assert drain.payload == body[96:112]
        assert drain.opt.etag == first.opt.etag
        assert drain.opt.size2 == len(body)
        assert drain.opt.block2.more  # drain is about coverage, not the M bit
        assert check(wire(s, last)).wire_bytes == drain.wire_bytes
        wire(s, busy, drop=True)

        replacement = request(40, block(0), b"\x08\x77", tags=tag)
        new = check(wire(s, replacement))
        assert new.opt.etag != first.opt.etag
        check(wire(s, start), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        wire(s, old_read, drop=True)
        wire(s, request(36, block(5), tags=tag), drop=True)
        assert check(wire(s, last)).wire_bytes == drain.wire_bytes
        assert check(wire(s, request(41, block(7), tags=tag))).payload == encoded(119, 2)[112:]


async def test_failed_slice_send_replays_and_commits_once(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        check(wire(s, request(1, block(0), b"\x08\x1e")))
        last = request(2, block(1), token=b"fail", non=True)
        wire(s, last, drop=True)
        assert check(wire(s, request(3, block(0), b"\x08\x1e")),
                     SERVICE_UNAVAILABLE, -errno.EBUSY).opt.max_age == 0
        check(wire(s, request(7, block(2))), SERVICE_UNAVAILABLE, -errno.EBUSY)

        recovered = check(wire(s, last))
        assert recovered.payload == encoded(30, 1)[16:32]
        assert check(wire(s, last)).wire_bytes == recovered.wire_bytes
        check(wire(s, request(4, block(2))))
        check(wire(s, request(5, block(0), b"\x08\x1e")))
        assert check(wire(s, request(6, block(2)))).payload == encoded(30, 2)[32:]


async def test_failed_reread_keeps_progress_receipt(dut, aiocoap_client, coap_endpoint):
    expected = encoded(34, 1)
    with connect(coap_endpoint) as s:
        check(wire(s, request(1, block(0), b"\x08\x22")))
        original = request(2, block(1))
        middle = check(wire(s, original))
        assert middle.payload == expected[16:32]

        wire(s, request(3, block(1), token=b"fail"), drop=True)
        assert check(wire(s, original)).wire_bytes == middle.wire_bytes
        next_slice = check(wire(s, request(4, block(2))))
        assert next_slice.payload == expected[32:]
        assert next_slice.opt.etag == middle.opt.etag


async def test_ipv6_peer_ports_isolate_guards_and_reads(dut, aiocoap_client, coap_endpoint):
    endpoint = ("::1", coap_endpoint[1])
    with connect(endpoint, socket.AF_INET6) as a, connect(endpoint, socket.AF_INET6) as b:
        assert a.getsockname()[1] != b.getsockname()[1]
        check(wire(a, request(1, block(0), b"\x08\x22")))
        middle = request(2, block(1))
        check(wire(b, middle), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        assert check(wire(a, middle)).payload == encoded(34, 1)[16:32]
        wire(b, middle, drop=True)


async def test_ordinary_calls_preserve_completed_download_replay(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        check(wire(s, request(1, block(0), b"\x08\x1c")))
        drain = request(2, block(1))
        last = check(wire(s, drain))
        assert last.opt.block2 == (1, False, 0)
        assert last.payload == encoded(28, 1)[16:]

        for count in range(2, 23):
            reply = check(wire(s, request(count + 1, payload=b"\x08\x03")))
            assert reply.opt.block2 is None
            assert reply.payload == encoded(3, count)
        assert check(wire(s, drain)).wire_bytes == last.wire_bytes
        assert check(wire(s, request(24, path=COUNT))).payload == b"\x08\x16"


async def test_small_terminal_and_invalid_options(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        start = request(1, block(0), b"\x08\x03", token=b"fail")
        wire(s, start, drop=True)
        reply = check(wire(s, start))
        assert reply.payload == encoded(3, 1)
        assert reply.opt.block2 == block(0)
        assert check(wire(s, start)).wire_bytes == reply.wire_bytes
        bad = request(2, block(0, 7), b"\x08\x03")
        check(wire(s, bad), BAD_REQUEST, -errno.EINVAL)
        wire(s, request(2, block(0), b"\x08\x03"), drop=True)
        bad = request(3, block(0), b"\x08\x03")
        bad.opt.block1 = block(0)
        check(wire(s, bad), BAD_OPTION, -errno.EINVAL)
        wire(s, request(3, path=FITTING), drop=True)
        recent = request(4, block(0), b"\x08\x03")
        recent_reply = check(wire(s, recent))
        assert recent_reply.payload == encoded(3, 2)
        check(wire(s, request(5, block(0), b"\x08\x77")))
        assert check(wire(s, recent)).wire_bytes == recent_reply.wire_bytes
        wire(s, start, drop=True)  # Its receipt was reclaimed, but its MID is still guarded.


def exhaust_read_guards(sock):
    for mid in range(1000, 1000 + 64 * 7, 7):
        check(wire(sock, request(mid, block(1))), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
    wire(sock, request(3, block(1)), drop=True)


async def test_read_guard_exhaustion_is_local_to_the_peer(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as a, connect(coap_endpoint) as b:
        exhaust_read_guards(a)
        assert check(wire(b, request(1000, block(0), b"\x08\x03"))).payload == encoded(3, 1)
        for mid in range(4, 12):
            check(wire(a, request(mid, block(0), b"\x08\x03")))
        wire(a, request(12, block(0), b"\x08\x03"), drop=True)
        # No admission and no second side effect; ordinary no-slot path remains.
        check(wire(a, request(13, path=FITTING)))
        assert check(wire(b, request(12, block(0), b"\x08\x03"))).payload == encoded(3, 10)


async def test_ordinary_split_reply_can_use_reserved_start_guard(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        exhaust_read_guards(s)
        start = request(4, payload=b"\x08\x77")
        first = check(wire(s, start))
        assert first.opt.block2 == (0, True, 2)
        assert first.payload == encoded(119, 1)[:64]
        assert check(wire(s, start)).wire_bytes == first.wire_bytes
        assert check(wire(s, request(5, path=COUNT))).payload == b"\x08\x01"


async def test_two_maximum_results_at_16_bytes(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        for run in (1, 2):
            mid = run * 1000
            # 507 data bytes plus protobuf fields give exactly 512 wire bytes.
            body = b"\x0a\xfb\x03" + bytes(i & 255 for i in range(507)) + bytes((16, run))
            for num in range(32):
                req = request(mid + num * 7, block(num), b"\x08\xfb\x03" if num == 0 else b"")
                resp = check(wire(s, req))
                assert resp.opt.size2 == 512
                assert resp.payload == body[num * 16:(num + 1) * 16]
                assert resp.opt.block2 == (num, num < 31, 0)
                if num == 0:
                    capped = check(wire(s, request(mid + 1, block(1, 3))))
                    assert capped.opt.block2 == (2, True, 2)
                    assert capped.payload == body[128:192]
            assert check(wire(s, req)).wire_bytes == resp.wire_bytes


async def test_read_at_exact_end_of_live_response(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        # A 28-byte field contributes 32 encoded bytes, exactly two blocks.
        first = check(wire(s, request(1, block(0), b"\x08\x1c")))
        assert first.opt.size2 == 32
        check(wire(s, request(2, block(2))), BAD_OPTION, -errno.EINVAL)
        last = check(wire(s, request(3, block(1))))
        assert last.opt.block2 == (1, False, 0)
        assert last.payload == encoded(28, 1)[16:]


async def test_ordinary_post_starts_block2_and_oversized_result_releases_slot(
    dut, aiocoap_client, coap_endpoint
):
    with connect(coap_endpoint) as s:
        # 508 data bytes plus protobuf fields produce 513 encoded bytes.
        oversized = request(1, payload=b"\x08\xfc\x03")
        reply = check(wire(s, oversized), REQUEST_ENTITY_TOO_LARGE, -errno.EMSGSIZE)
        assert not reply.payload and reply.opt.block2 is None
        assert check(wire(s, oversized), REQUEST_ENTITY_TOO_LARGE,
                     -errno.EMSGSIZE).wire_bytes == reply.wire_bytes

        first = check(wire(s, request(2, payload=b"\x08\x77")))
        body = encoded(119, 2)
        assert first.opt.block2 == (0, True, 2)
        assert first.opt.size2 == len(body)
        assert first.opt.etag
        assert first.payload == body[:64]
        assert check(wire(s, request(3, block(1, 2)))).payload == body[64:]


async def test_fitting_ordinary_replies_do_not_fill_one_peers_guards(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        for mid in range(1, 201):
            reply = check(wire(s, request(mid, payload=b"\x08\x03")))
            assert reply.opt.block2 is None
            assert reply.payload.startswith(encoded(3, 0)[:-1])
        assert check(wire(s, request(201, path=COUNT))).payload == b"\x08\xc8\x01"


async def test_fitting_ordinary_replies_do_not_pin_peer_rows(dut, aiocoap_client, coap_endpoint):
    # Keep sockets open so the kernel cannot reuse a port during the test.
    with ExitStack() as stack:
        sockets = [stack.enter_context(connect(coap_endpoint)) for _ in range(20)]
        assert len({s.getsockname()[1] for s in sockets}) == len(sockets)
        for count, s in enumerate(sockets, 1):
            reply = check(wire(s, request(1, payload=b"\x08\x03")))
            assert reply.opt.block2 is None
            assert reply.payload == encoded(3, count)


async def test_fitting_ordinary_reply_has_ordinary_retry_behavior(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        req = request(1, payload=b"\x08\x3c")  # 60 data bytes, exactly 64 encoded.
        for count in (1, 2):
            reply = check(wire(s, req))
            assert reply.opt.block2 is None
            assert reply.payload == encoded(60, count)


async def test_potentially_split_ordinary_post_is_refused_before_dispatch_when_full(
    dut, aiocoap_client, coap_endpoint
):
    with ExitStack() as stack:
        s = stack.enter_context(connect(coap_endpoint))
        check(wire(s, request(1, block(0, 2), b"\x08\x77")))
        req = request(2, payload=b"\x08\x03", tags=(b"other",))
        busy = check(wire(s, req), SERVICE_UNAVAILABLE, -errno.EBUSY)
        assert busy.opt.max_age == 0
        for mid in range(100, 180):
            check(wire(s, request(mid, payload=b"\x08\x03", tags=(b"other",))),
                  SERVICE_UNAVAILABLE, -errno.EBUSY)
        peers = [stack.enter_context(connect(coap_endpoint)) for _ in range(10)]
        for peer in peers:
            check(wire(peer, req), SERVICE_UNAVAILABLE, -errno.EBUSY)
        assert check(wire(s, request(3, path=COUNT))).payload == b"\x08\x01"
        assert check(wire(s, request(4, block(1, 2)))).payload == encoded(119, 1)[64:]
        assert check(wire(s, req)).payload == encoded(3, 2)
        fresh_peer = stack.enter_context(connect(coap_endpoint))
        assert check(wire(fresh_peer, req)).payload == encoded(3, 3)


async def test_invalid_ordinary_posts_do_not_pin_guards(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        for mid in range(1, 81):
            malformed = request(mid, payload=b"\x08\x03")
            malformed.opt.add_option(OpaqueOption(OptionNumber(97), b""))
            check(wire(s, malformed), BAD_OPTION, -errno.EINVAL)
            oversized = request(mid + 100, payload=b"\x00" * 7)
            check(wire(s, oversized), REQUEST_ENTITY_TOO_LARGE, -errno.EMSGSIZE)
        assert check(wire(s, request(300, payload=b"\x08\x03"))).payload == encoded(3, 1)


async def test_enrolled_request_checks_transfer_key_limit(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        # Stay within Zephyr's per-option limit so the aggregate key
        # boundary is reached in the frontend, not the upstream parser.
        prefix = ("q" * 10,) * 5
        # Each key entry has four framing bytes; Content-Format has two value bytes.
        query_len = 128 - sum(4 + len(value) for value in READ + prefix) - (4 + 2) - 4
        too_long = request(1, block(0), b"\x08\x03")
        too_long.opt.uri_query = (*prefix, "q" * (query_len + 1))
        check(wire(s, too_long), BAD_OPTION, -errno.EINVAL)

        exact = request(2, block(0), b"\x08\x03")
        exact.opt.uri_query = (*prefix, "q" * query_len)
        assert check(wire(s, exact)).payload == encoded(3, 1)


@pytest.mark.parametrize(
    ("number", "value"),
    [
        (OptionNumber.BLOCK2, b"\x00" * 4),
        (OptionNumber.SIZE1, b"\x00" * 5),
        (OptionNumber.REQUEST_TAG, b"123456789"),
        (OptionNumber.ACCEPT, b"\x00" * 3),
        (OptionNumber.CONTENT_FORMAT, b"\xfd\xe9"),  # duplicate
    ],
    ids=["block2-length", "size1-length", "request-tag-length", "accept-length", "content-format-repeat"],
)
async def test_invalid_option_is_rejected_before_dispatch(
    dut, aiocoap_client, coap_endpoint, number, value
):
    with connect(coap_endpoint) as s:
        malformed = request(1, payload=b"\x08\x03")
        malformed.opt.add_option(OpaqueOption(number, value))
        check(wire(s, malformed), BAD_OPTION, -errno.EINVAL)
        assert check(wire(s, request(2, block(0), b"\x08\x03"))).payload == encoded(3, 1)


async def test_progress_idle_and_absolute_deadlines(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as s:
        start = request(1, block(0), b"\x08\x77")
        check(wire(s, start))
        for i in range(1, 6):
            await asyncio.sleep(0.55)
            check(wire(s, request(1 + i, block(i))))
        await asyncio.sleep(0.60)
        check(wire(s, request(9, block(6))), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        check(wire(s, start), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)

        start = request(10, block(0), b"\x08\x77")
        check(wire(s, start))
        await asyncio.sleep(0.65)
        check(wire(s, start))
        check(wire(s, request(11, block(1))))  # first new coverage
        await asyncio.sleep(0.65)
        check(wire(s, request(12, block(1))))  # fresh MID, no coverage
        await asyncio.sleep(0.48)
        check(wire(s, request(13, block(2))), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
