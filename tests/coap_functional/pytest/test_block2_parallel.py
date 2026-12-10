"""Verify admission and replay with two active operation slots."""

import errno

import pytest
from aiocoap import REQUEST_ENTITY_INCOMPLETE, SERVICE_UNAVAILABLE

from test_block1_block2 import RECORD, continued, upload
from test_block2_state import block, check, connect, encoded, request, wire

pytestmark = pytest.mark.asyncio


async def test_ipv4_peer_ports_isolate_enrolled_transfers(dut, aiocoap_client, coap_endpoint):
    with connect(coap_endpoint) as a, connect(coap_endpoint) as b:
        assert a.getsockname()[1] != b.getsockname()[1]
        # Enroll both peers before checking a read, so a missing peer row
        # cannot mask a lookup that ignores the operation's peer.
        assert check(wire(b, request(1, block(0), b"\x08\x03"))).payload == encoded(3, 1)
        check(wire(a, request(2, block(0), b"\x08\x22")))
        middle = request(3, block(1))
        check(wire(b, middle), REQUEST_ENTITY_INCOMPLETE, -errno.ENODATA)
        assert check(wire(a, middle)).payload == encoded(34, 2)[16:32]
        wire(b, middle, drop=True)


async def test_same_key_upload_restart_is_busy_even_with_spare_slot(dut, aiocoap_client, coap_endpoint):
    body = b"\x0a\x12" + bytes(range(18))
    with connect(coap_endpoint) as s:
        continued(s, upload(1, 0, body[:16], path=RECORD))
        restart = upload(2, 0, body[:16], path=RECORD)
        assert check(wire(s, restart), SERVICE_UNAVAILABLE, -errno.EBUSY).opt.max_age == 0
        continued(s, upload(3, 0, body[:16], path=RECORD, tags=(b"other",)))


async def test_two_active_transfers_leave_room_for_a_completed_receipt(
    dut, aiocoap_client, coap_endpoint
):
    with connect(coap_endpoint) as s:
        for mid, tag in ((1, b"a"), (2, b"b")):
            first = check(wire(s, request(mid, block(0), b"\x08\x19", tags=(tag,))))
            assert first.payload == encoded(25, mid)[:16]
        third = request(3, block(0), b"\x08\x19", tags=(b"c",))
        assert check(wire(s, third), SERVICE_UNAVAILABLE, -errno.EBUSY).opt.max_age == 0

        drain = request(4, block(1), tags=(b"a",))
        last = check(wire(s, drain))
        assert last.payload == encoded(25, 1)[16:]

        third = request(5, block(0), b"\x08\x19", tags=(b"c",))
        assert check(wire(s, third)).payload == encoded(25, 3)[:16]
        assert check(wire(s, drain)).wire_bytes == last.wire_bytes
        for mid, tag, count in ((6, b"b", 2), (7, b"c", 3)):
            last = check(wire(s, request(mid, block(1), tags=(tag,))))
            assert last.payload == encoded(25, count)[16:]
