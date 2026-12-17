# Cider + Mither submission

Front: direct

This submission uses Mither to generate several decision components that the
server calls on the request path. Cider owns orchestration: the io_uring loop,
listeners, sockets, SQLite, buffers, base64/HMAC verification, the clock, and
response sending. Mither is not a replacement for that runtime. It is the
source of the emitted decision modules that Cider invokes.

## What is Mither?

Mither is a small, total programming language inspired by Lean 4. Programs are
checked by a kernel, proofs erase before code generation, and recursion is
written with structurally bounded recursors rather than general recursion.
Mither's backend emits Cider source (`.cid`) instead of machine code.

It is Lean-inspired, not Lean-compatible. Mither is a much smaller Rust
implementation with a limited surface language: no general recursion, no
`sorry`, no user macros, and no heap allocation in the freestanding profile.
Side effects cross a small trusted `extern` ABI implemented in Cider.

## Mither components

Four independent Mither modules generate four Cider modules. Each is exported
as an arity-0 wrapper and called from `handle_request` or one of its helpers:

- `mither/HttpLine.mth` -> `mither_http_line` (`src/http_line.cid`).
  Classifies the HTTP method from its bytes, classifies the path, counts query
  parameters, and decides whether the query shape is valid.
- `mither/JsonShape.mth` -> `mither_json_shape` (`src/json_shape.cid`).
  Decides whether the body is a top-level object, contains a `body` key with a
  string value, has a non-empty trimmed value, fits the 500-codepoint range,
  and whether the body needs JSON escaping. UTF-8 codepoint counting is done
  by a bounded Mither loop over bytes read through a trusted extern.
- `mither/JwtShape.mth` -> `mither_jwt_shape` (`src/jwt_shape.cid`).
  Checks alg/exp/sub/username presence, counts numeric digits in the payload,
  compares `exp` with the current time, and decides the 401 outcome. Cider
  performs base64 decoding, HMAC-SHA256 verification, and time measurement.
- `mither/ResponsePlan.mth` -> `mither_response_plan` (`src/response_plan.cid`).
  Maps error kinds to HTTP statuses and message identifiers, and selects the
  response format used by Cider.

The generated modules are much larger than a single decision step. The `.mth`
sources under `mither/` and the wrapper files at the top level are the source
of truth; the emitted `.cid` files under `src/` are committed because Mither is
not yet open source. `build.sh` compiles those committed files directly and
does not require Mither. The generated code reaches the server only through
nine trusted `mither_*` externs, each implemented once in `src/main.cid`.
`tests/runtime_audit.txt` records the `mither check --audit` output.

## Compiler pins

- Mither: `ff952f0d7098d5f2e99bda9e1f4f5922cd7136e7`
- Cider v4: `e54015ec83aa2b5fb814ed0e8ecac0c942688fb5`, built with `--codegen=fast`

Generated with:
`mither build <wrapper>.mth <decl> --shim bare --profile freestanding --codegen fast --monomorph`

## Build and run

```sh
./install.sh   # root: installs Cider; Mither is not needed
./build.sh     # compiles committed emitted Cider + shim into bin/server
./start.sh     # foreground server
```

Build artifacts, `vendor/`, `bin/`, and caches are ignored. The submitted
sources are the `.mth` files, emitted `.cid` files, Cider shim, C helpers,
scripts, and this README.

## Verification

Local conformance with the pinned Cider compiler: **passed=42 failed=0**.

No official benchmark score is claimed here.
