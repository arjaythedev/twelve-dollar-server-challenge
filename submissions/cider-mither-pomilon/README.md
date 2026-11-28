# Cider + Mither submission

Front: direct

This submission combines a Mither-generated freestanding noalloc decision step
with the proven Cider io_uring runtime. `server_cases.mth` exports
`mither_server_step`, which is generated into Cider source by pinned Mither and
called from the request path. A hand-written Cider shim owns `_start`, io_uring,
listeners, sockets, SQLite, response arenas, and all trusted extern
implementations.

## What is Mither?

Mither is a small dependently typed, total programming language inspired by
Lean 4. Its compiler emits Cider source (`.cid`) instead of machine code. It
keeps Lean-style ideas such as inductive types, elaboration, proofs, and proof
erasure, while targeting Cider as its backend. Programs must terminate: general
recursion and `sorry` are not allowed, recursion is structurally bounded, and
proofs erase before code generation. Its freestanding noalloc profile emits
Cider functions that do not allocate and reach the outside world only through
trusted `extern` functions.

It is Lean-inspired, not Lean-compatible. Mither is a much smaller Rust
implementation with a deliberately limited surface language and a Cider
backend instead of Lean's native/LLVM-oriented compilation. It has no general
recursion, no `sorry`, no quotients or universe polymorphism, no user macros,
and no `Exists`; IO and arrays are restricted, especially in the freestanding
profile, where side effects must cross a small trusted extern ABI. This makes
Mither closer to a total, proof-first source language for generating Cider
modules than a general-purpose theorem prover.

In this submission, Mither computes the request decision: it inspects the
request/context words through externs and returns a single action code. The
Cider shim performs the side effects (io_uring, sockets, SQLite, buffers, and
HTTP responses). Mither is therefore not a replacement for the Cider runtime;
it is the source of the generated decision logic that the Cider runtime calls.

## Mither sources and emitted Cider

Mither is not yet open source, so this submission includes both sides of the
generated artifact:

- `*.mth` files are the Mither source of truth for the generated decision step.
- `src/generated.cid` is the emitted Cider implementation of `server_cases.mth`
  and its imported Mither modules. It contains `mither_server_step` and the
  generated helpers.
- `build.sh` compiles the committed emitted Cider directly. It does **not**
  require Mither to build the server. The emitted file is checked into the
  submission so the build is reproducible from the submitted sources alone.

The emitted implementation was produced with:
`mither build server_cases.mth server_step --shim bare --profile freestanding --codegen fast --monomorph`.

## Trusted boundary

The generated module declares 11 trusted `mither_` externs (ALU, input bytes,
output, time, JWT, SQL, diagnostics). Each has exactly one Cider implementation
in `src/main.cid`; `mither check --audit` reports exactly those 11 axioms.

## Compiler pins

- Mither v2: `Pomilon/Mither@ff952f0d7098d5f2e99bda9e1f4f5922cd7136e7`
- Cider v4: `Pomilon/Cider@e54015ec83aa2b5fb814ed0e8ecac0c942688fb5`, compiled with `--codegen=fast`

## Build and run

```sh
./install.sh   # root: builds Cider into /opt/cider-mither; Mither is optional for regeneration
./build.sh     # normal user: compiles committed emitted Cider + shim into bin/server
./start.sh     # foreground server
```

Generated objects, `build/`, `target/`, `vendor/`, `bin/`, and `.cider-cache/`
are ignored. Only `.mth`, emitted `.cid`, Cider shim, scripts, and README are
submitted.

## Verification

Local conformance with the pinned Cider compiler: **passed=42 failed=0**.

No official benchmark score is claimed here.
