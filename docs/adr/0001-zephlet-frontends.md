# ADR-0001 — Zephlet frontends

Status: Proposed
Date: 2026-05-18
Supersedes: —

## Context

A zephlet exposes its domain logic through a single uniform envelope
(`struct zephlet_call`) on a pair of zbus channels:

- `chan_<name>_command` — pointer channel, sync listener, one observer.
- `chan_<name>_events`  — value channel, async fan-out.

Today the only caller is **local C code** (other zephlets, app `main`,
adapters). We want to expose the same operations over the network or over
other transports (CoAP first; gRPC / MQTT / JSON-over-UART later) **without
touching any zephlet's domain logic, handler signatures, envelope shape, or
core codegen output for the local path**.

## Decision

Introduce **frontends** as a first-class concept in the zephlet infra.

A *frontend* is an additive transport edge that:

1. Translates an inbound transport request into a stack-local
   `struct zephlet_call`.
2. Publishes that envelope on the target instance's `chan_<name>_command`
   channel (sync listener mutates in place).
3. Translates the mutated envelope back into a transport response.
4. For events, attaches an async listener to `chan_<name>_events` and emits
   transport-specific notifications.

Frontends share these invariants:

- **Envelope-bound.** A frontend never reads zephlet `config`/`data`
  directly; everything goes through the envelope.
- **Per-frontend opt-in.** A zephlet is exposed over a given frontend only
  when it sets that frontend's option. Default is not-exposed. As with
  nanopb's generator options, it is set in either place, or both: a custom
  service option in the `.proto` (`option (zephlet.coap) = true;`, from
  `zephlet_options.proto`), or a line in the options file beside it,
  `<prefix>.zephlet.options` (`TickApi coap:true lua:true`), which has the
  syntax of nanopb's `.options` files and keeps the `.proto` plain
  protobuf, portable to any other generator. The proto overrides the file.
- **Build-gated.** Each frontend has its own Kconfig (e.g.
  `CONFIG_ZEPHLETS_COAP`, `CONFIG_ZEPHLETS_GRPC`) defaulting to `n`. With a
  frontend disabled, the build's stripped section hash (`.text`, `.rodata`,
  `.data`, `.bss`) is **identical** to a pre-frontend reference build. No
  symbol, observer, or section entry from the frontend may leak in.
- **Per-frontend codegen artifact.** When a zephlet opts in to frontend `F`,
  codegen emits a sibling artifact `<prefix>_<F>_interface.{h,c}` alongside
  the existing `<prefix>_interface.{h,c}`. The core `_interface.{h,c}` files
  gain only the **frontend-aggregator macro plumbing** (a per-type
  aggregator that lists known frontends' hooks, plus a default-empty hook
  for each); their semantic output for the local-path (handlers, wrappers,
  events emitter, readiness query) is **unchanged**. When no frontend is
  opted-in for a type, the aggregator expands to nothing and the build
  output is byte-equivalent at link time.
- **No per-call shared state in the frontend.** Each inbound request maps
  to a stack-local envelope; concurrency is bounded by the transport's
  own request handling, not by a frontend semaphore.
- **No proto schema on the device.** Frontends may expose *resource
  discovery* (e.g. `/.well-known/core` for CoAP, gRPC reflection) but
  shipping a binary `FileDescriptorSet` is per-frontend, behind its own
  Kconfig, and not v1 for any frontend.
- **Per-frontend runtime in its own subdir.** Frontend runtime code lives
  under `modules/lib/zephlet/frontends/<name>/`. The infra root stays the
  core zephlet contract.

## Consequences

- Multiple frontends compose: a single zephlet can opt in to CoAP **and** a
  future MQTT frontend; both go through the same envelope; neither knows
  about the other.
- The "RPC mapping shape" (`<type>/{instance}/{method}` segments, header
  carriage of errno, etc.) is **per-frontend** and documented in each
  frontend's own plan/ADR.
- The disabled-build hash gate must be wired into CI as a standing check;
  every frontend phase ends by re-asserting the gate.
- Adding a new frontend = (a) one Kconfig, (b) one options-file key,
  (c) one codegen branch, (d) one runtime module — no zephlet rewrite.

## Addendum: shell's hook is gated by Kconfig alone, no per-service opt-in

The shell frontend (#53, [`../plans/shell-frontend.md`](../plans/shell-frontend.md))
follows the aggregator-hook pattern above exactly — `_ZLET_SHELL_HOOK_<type>`
is chained into `_ZLET_FRONTEND_HOOKS_<type>` right alongside
`_ZLET_COAP_HOOK_<type>`, so a plain `ZEPHLET_NEW(...)` call registers the
instance under the `zlet` shell root with **no app-level code at all**,
the same zero-boilerplate experience CoAP already gives an opted-in
zephlet. The one real difference is narrower than it first looks: shell
has **no per-service proto opt-in**.

- **Why no per-service opt-in.** CoAP's opt-in exists because a network
  frontend changes a zephlet's *exposure surface* — a proto author must
  consciously choose to put an RPC on the wire. Shell has no such
  question: `CONFIG_ZEPHLETS_SHELL=y` already means "local, privileged
  console access to this binary," a broader trust boundary than any
  individual zephlet's opt-in could narrow. So the shell hook is a plain
  `#if defined(CONFIG_ZEPHLETS_SHELL) ... #else ... #endif` in
  `zephlet_interface.h.jinja` — no `#ifndef`-guarded default-empty
  fallback waiting to be overridden by an included per-service header,
  because there is no per-service override to make. This is actually
  *simpler* than CoAP's own hook to reason about: the `#else` branch is
  the only definition of `_ZLET_SHELL_HOOK_<type>` in a disabled build,
  so "did a hook leak into the disabled build" has no failure mode to
  check for.
- **Root registration needs no manifest.** CoAP has no equivalent
  problem to begin with — each opted-in instance is an independent
  `COAP_RESOURCE_DEFINE`, dispatched by URI path, with no single tree
  that has to enumerate every instance. Shell's `zlet` root command
  *is* one such tree, but Zephyr's shell subsystem already ships the
  primitive for exactly this: `SHELL_SUBCMD_SET_CREATE` +
  `SHELL_SUBCMD_ADD` (`zephyr/include/zephyr/shell/shell.h`) let
  multiple translation units add children to one named, iterable-linker-
  section-backed parent — the same mechanism the in-tree `kernel`/
  `thread` shell commands use
  (`zephyr/subsys/shell/modules/kernel_service/`). `zlet` itself is
  defined once, unconditionally, in `frontends/shell/zephlet_shell_root.c`;
  each instance's own `SHELL_SUBCMD_ADD((zlet), ...)` call (inside
  `ZLET_SHELL_INSTANCE`, invoked by the hook) adds itself independently.
  No central list of instance names exists anywhere.
- **The one thing that *is* unconditional**, matching CoAP's aggregator
  spirit: `<TYPE>_SHELL_METHODS`/`_ZLET_SHELL_METHODS_APPLY_<type>` in
  `<prefix>_interface.h` always render, opt-in or not (verified
  byte-identical across the CoAP opt-in toggle by
  `test_shell_methods_invariant_across_coap_opt_in`). They cost nothing
  unused: a `#define` table is not a function call, and nothing
  references it unless `ZLET_SHELL_INSTANCE` is invoked for that type.

## Addendum: per-RPC `shell` option

Shell still has no per-service opt-in, but an rpc can now leave the shell:
`option (zephlet.shell) = false;` in its body, or `<Service>.<rpc> shell:false`
in `<prefix>.zephlet.options` (an `fnmatch()` mask over the rpc names, as
nanopb's `Message.field` lines are). The use is narrowing a console, not
guarding a trust boundary — an rpc that is destructive, test-only or simply
noisy at the prompt — so the argument above stands: the option hides, it does
not secure, and the rpc stays reachable from C and every other frontend.

- **Only the shell tables are filtered.** Codegen drops a hidden rpc from
  `<TYPE>_SHELL_METHODS` and `_ZLET_SHELL_METHODS_APPLY_<type>`; method ids,
  the dispatch table and `<prefix>_interface.c` are unchanged
  (`test_shell_option_keeps_method_ids_and_other_outputs`).
- **The paste prefix resolves among shown rpcs only**, so a response never
  prints a command line the shell would reject.
- **All hidden means no instance.** With every rpc hidden the hook expands to
  nothing, rather than registering an instance with an empty subcommand set.
- **Per-rpc keys are kept apart from service keys**: each is an error on the
  other's kind of line, so a per-rpc `coap` or `lua` can be added later the
  same way without changing what an existing line means.

## Alternatives considered

- **Rewrite each zephlet for each transport.** Rejected: explodes
  maintenance, breaks the single-envelope invariant, makes domain logic
  transport-aware.
- **Single "bridge zephlet" per transport.** Rejected: every other zephlet
  would need to publish/subscribe in the bridge's terms; defeats the goal
  of leaving domain logic untouched.
- **Hand-written transport stubs (no codegen).** Rejected: duplicates
  schema knowledge already in the per-zephlet proto and drifts as protos
  evolve.

## Open frontend designs

| Frontend | Status | Plan |
|---|---|---|
| CoAP | Proposed (v1) | [`../plans/coap-frontend.md`](../plans/coap-frontend.md) |
| Shell | Implemented (v2) | [`../plans/shell-frontend.md`](../plans/shell-frontend.md) (v1 design, superseded — see the addendum below) |
| Lua | Implemented | [`../../frontends/lua/README.md`](../../frontends/lua/README.md) (see the addendum below) |
| gRPC | Deferred | — |
| MQTT | Deferred | — |

## Addendum: the shell frontend delegates parsing to nanopb-textformat

The v1 shell frontend parsed RPC arguments itself, dispatching each field
through a macro that pasted nanopb's own `htype`/`ltype` X-macro tokens
into macro names. That supported exactly one field shape —
`STATIC SINGULAR <scalar>` — and *failed to build* on any other, so one
`optional` or one submessage anywhere in an RPC's request or response
broke the whole app's build, app-wide, with an error that named neither
the field nor the zephlet.

It cannot be extended to cover the rest, for two reasons that are facts
about the tools rather than about the design:

- **nanopb descriptors carry no field names.** `pb_field_iter_t` exposes
  `tag`, `data_size`, `array_size`, `type`, `pField`, `pData`, `pSize`
  and `submsg_desc` — no name. Names exist only as stringified X-macro
  tokens.
- **The C preprocessor cannot recurse.** A macro is not re-expanded
  inside its own expansion, so a field-dispatch macro cannot descend into
  a submessage's field list. It dies at the *first* level of nesting, not
  at some configurable depth. Covering depth *N* would mean hand-written
  `PARSE_FIELD_D0/D1/D2/…` ladders with a hard cap.

So parsing and printing move to
[zephyr-nanopb-textformat](https://github.com/rodrigopex/zephyr-nanopb-textformat)
(pinned at v0.7.0, where each print style is a named wrapper, every
function returns `int` Zephyr-style, and either direction can be
configured out),
which resolves both: it builds a companion descriptor tree from
`<MSG>_FIELDLIST` at compile time, keeping the names, and walks it
**iteratively** with an explicit frame array. RPC arguments become
protobuf text format — a published standard that round-trips through
`protoc`, rather than a path syntax invented here.

What this costs, stated plainly:

- **An external dependency**, pinned by tag in the app's `west.yml`.
- **This ADR's own "compile-time only" stance for the shell.** The v1
  header claimed "nothing here walks a message's fields at runtime". Per
  the preprocessor point above, that was never attainable for nested
  messages; the claim held only because nested messages did not build.
- **Flash**: ~5.1 KB of library code plus `12 x (fields + 1) + 12` bytes
  and the field-name strings per message descriptor. No static RAM, and
  ~400 bytes of stack per call.

What it buys, beyond the shapes: values that the positional grammar could
not express at all (a string containing a space; a mixed text/binary
bytes payload), and range checking. The v1 frontend assigned through a
narrowing C cast with no range check, so a value past a field's width
truncated silently; every numeric write now dispatches on the field's own
`data_size`, read from the descriptor.

One integration detail is load-bearing rather than stylistic: every RPC
leaf is registered `SHELL_OPT_ARG_RAW`. Rejoining `argv` is broken three
ways, all silent: `CONFIG_SHELL_ARGC_MAX` (default 20) makes the shell drop
tokens past the cap, `z_shell_make_argv()` collapses whitespace and strips
quotes and backslashes, and an escape like `\x0F` would lose its backslash
before the handler ran.

`CONFIG_SHELL_WILDCARD` needs no attention, which is worth recording
because the library's own docs advise disabling it whenever a command takes
a raw argument. `active_cmd_prepare()` sets `args_left = mandatory - 1` for
a raw command (`zephyr/subsys/shell/shell.c:589`), so at `mandatory = 1`
the parse loop stops the moment the RPC leaf is found: nothing after the
RPC name is tokenised, and only tokens the loop walks reach
`z_shell_wildcard_process()`. The rewrite that would destroy a message,
`z_shell_wildcard_finalize()`, runs only when a *command-name* token
matched a wildcard.

That immunity belongs to `mandatory = 1` specifically. At 2 or more the
loop runs another iteration over a tokenised argument, which can set
`wildcard_found` and trigger the rewrite — so the library's advice is sound
in general and simply does not bind here. An earlier revision of this work
enforced the setting with a `BUILD_ASSERT`; that broke
`coap_functional.dual_frontend`, which enables the shell without it, and
was removed once building with `CONFIG_SHELL_WILDCARD=y` showed `*` and `?`
round-tripping intact through string, bytes and repeated-string values,
including a wildcard in the instance-name position. Requiring a Kconfig
symbol of every consumer is a real ergonomic cost, and this one bought
nothing.

## Addendum: the Lua frontend

The Lua frontend is the first frontend whose consumer runs in the same
image. A Lua script on lua_zephyr's `zephyr.async` scheduler calls commands
and handles events. Like CoAP, it has a per-service opt-in, `lua:true` in
the options file: a type without it gets an empty hook and
empty generated files, so a script reaches only the types it is meant to and
the image carries no bindings for the rest. For an opted-in type the hook is
gated by `CONFIG_ZEPHLETS_LUA`. Its generated artifacts sit
next to CoAP's: `<prefix>_lua_interface.{h,c}`, which are included or compiled
only with the frontend on, and `<prefix>_lua_meta.lua` (LuaLS annotations).
The `=n` image is therefore unchanged.

Four decisions are specific to it:

- **Commands reuse the typed wrappers.** A generated trampoline per RPC calls
  `<type>_<rpc>()`, rather than building a `zephlet_call` like CoAP does. A
  Lua command takes exactly the C caller's path.
- **Events cross threads by copy only.** The Lua state's allocator, VM and
  scheduler are owned by one thread and are not thread-safe. The per-instance
  listener therefore copies into fixed C staging slots and rings a data-less
  doorbell channel, which is the only thing `zephyr.async` awaits. Two Lua
  tasks drain staging into a Lua-heap FIFO. One persistent dispatcher
  coroutine runs the policies.
- **Policies are static.** They are added (`inst:add_policy(fn)`) in the
  script's main chunk and sealed when it returns. Instances without one are
  then filtered in the listener, which bounds the cost of the frontend to the
  sources the script actually uses.
- **Tasks can also wait for events.** `inst:await()` and `z.await_any()` give
  each calling `zephyr.async` task its own queue per instance, which the
  drain fills beside the policy FIFO. The waiter parks on the same doorbell
  with `chan:await`, so this needs no change to lua_zephyr: a zephlet events
  channel cannot be awaited directly, and the frontend translates the
  doorbell into typed events itself. An instance becomes staged on its first
  await.
- **Instance names for LuaLS come from the ELF.** Codegen runs per type and
  never sees instances. The hook names each instance record
  `__zlet_lua__<type>__<instance>`, and a post-build step reads those symbols
  back. The resulting list is exact, and Kconfig-disabled instances are left
  out.

## Addendum: bounded UDP Block2 RPC delivery

Block2 POSTs address one active response per normalized UDP peer, resolved RPC,
and exact cache-key options (including the ordered Request-Tag list). Payload,
token and MID are not part of that key. A bodyless nonzero Block2 POST only
reads; it never runs a handler. Read offsets use the request's block size
before applying the server cap. A slot releases when every byte has been
submitted successfully, not just the highest-offset slice. New coverage
refreshes the 10 s idle limit; the 247 s absolute limit does not move.

Admission is bounded: one active operation by default, with eight peer rows
and 64 general plus eight start-reserved MID guards per row. A guarded request
can replay only with retained exact datagram evidence, and never reads a
replacement result. Terminal and drain-causing replies have bounded replay
storage: one receipt per configured active slot plus one to keep a completed
reply replayable while all slots are occupied. Starting a transfer can reclaim
older completed receipts without releasing their guards. More active slots
are configurable at additional RAM cost; competing requests are not queued.
Other old MIDs may be dropped. Guards last 247 s from admission,
including for tracked explicit block-wise rejections. A busy request gets `5.03` with
Max-Age 0; if no guard can be reserved the request is silently dropped.
After a failed positive submission, the frontend keeps that exchange
pending for exact retry and does not let fresh reads displace it.
Ordinary requests whose generated reply maximum fits one block bypass slot
admission but not existing guards. With Block2 enabled, a POST without block
options that might need splitting reserves capacity before dispatch. An
ordinary refusal before dispatch keeps no guard, so retrying the same MID
may dispatch once capacity is free. If the reply fits, the frontend releases
the slot and that request's guard, so a retry has ordinary POST semantics
and may dispatch again. Explicit block-wise requests and replies that need
splitting keep their guards after drain, including a terminal `4.13` for
an encoded response too large to retain.
Restart ends the volatile guarantee. Serialize operations with the same key;
use distinct tags for overlap and compare response ETags. Use one logical local endpoint per
listener; the callback does not identify the original local destination.

CoAPS RPCs remain single datagrams: the callback cannot identify the DTLS
association, so it rejects explicit block options rather than sharing cached
state across associations. Neither block-wise RPC feature changes discovery
or Observe scope.

### Block1 uploads and combined RPCs

Block1 adds ordered, atomic upload to the same UDP RPC operation and MID
guards, not a new upload API or a second replay cache. Resolve the RPC and
check `min(configured upload capacity, generated request maximum)` before
accepting bytes. A valid next fragment appends at the wire byte offset;
gaps or conflicting overlaps do not alter the prefix. Only new contiguous
bytes refresh upload idle. An intermediate `2.31` acknowledges the received
NUM and may advertise a smaller SZX. A complete request is decoded once,
then dispatched at most once for the operation.

Only initial requests can acquire an operation slot. Nonzero fragments
and reads are classified first, reserve a guard, and either use the matching
operation or fail without allocating a slot. With both switches enabled,
the operation keeps its slot and original absolute deadline across upload,
dispatch, and sequential download. The bulk buffer is reused for the
response after decoding the request. Without Block2, a sendable ordinary
reply is retained with its final Block1 acknowledgement instead.

Exact replay evidence includes the initial upload acknowledgement, latest
accepted non-final fragment while uploading, terminal exchange, and the
drain-causing slice. The most recent fresh-MID terminal/response replay can
also have exact evidence. A matching fresh-MID nonzero final may replay
the current terminal result; it cannot publish again or start an upload.
After split-body retirement, exact requests that depended on those bytes
receive `4.08`; only the drain slice and self-contained terminal replies
keep their bytes. A matching fresh-MID repeat of the last nonzero,
non-final upload fragment can receive `2.31` without advancing or refreshing idle; that
repeat need not retain its own exact reply. Reclaimed receipts leave their
original MID guards intact. Neither a reboot nor a new same-key generation
with unseen MIDs can identify a relinquished transfer.

Block1-only and Block2-only remain independently configurable. The shared
settings retain their existing `ZEPHLETS_COAP_BLOCK2_*` names so existing
deployments don't silently change guard or concurrency limits. The core,
zbus dispatch, protobuf schemas, and handler signatures do not change.
