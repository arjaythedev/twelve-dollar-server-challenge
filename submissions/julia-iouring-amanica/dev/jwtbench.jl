# Dev-only microbenchmark of HS256 signature variants (PLAN 7.1). Runs inside the dev container:
# dev/ct.sh jwtbench. Every variant computes the full HMAC over each token (rule 5); they differ only in
# what is set up once (the key) and what each call pays for (OpenSSL 3's one-shot HMAC() fetches the
# digest, allocates a context and hashes both key pads on every call). Each must match HMAC() exactly.
include(joinpath(@__DIR__, "..", "src", "JuliaRaw.jl"))
const JR = JuliaRaw
const CRYPTO = JR.LIBCRYPTO

const CALLS = 1_000_000
const KEY = Vector{UInt8}(codeunits("twelve-dollar-challenge"))
const TOKEN = let text = read(joinpath(@__DIR__, "..", "..", "..", "seed", "tokens.json"), String)
    found = match(r"\"token\":\"([^\"]+)\"", text)
    Vector{UInt8}(codeunits(found.captures[1]))
end
const MSGLEN = findlast(==(UInt8('.')), TOKEN) - 1          # header.payload

const EVP = ccall((:EVP_sha256, CRYPTO), Ptr{Cvoid}, ())

# 1. what the server does now
function oneshot!(mac)
    GC.@preserve TOKEN KEY mac ccall((:HMAC, CRYPTO), Ptr{UInt8},
        (Ptr{Cvoid}, Ptr{UInt8}, Cint, Ptr{UInt8}, Csize_t, Ptr{UInt8}, Ptr{Cuint}),
        EVP, KEY, length(KEY), TOKEN, MSGLEN, mac, C_NULL)
end

# 2. one HMAC_CTX keyed once; Init_ex with a NULL key reuses the key pads
const HCTX = Ref{Ptr{Cvoid}}(C_NULL)
function hctx_init()
    HCTX[] = ccall((:HMAC_CTX_new, CRYPTO), Ptr{Cvoid}, ())
    ccall((:HMAC_Init_ex, CRYPTO), Cint, (Ptr{Cvoid}, Ptr{UInt8}, Cint, Ptr{Cvoid}, Ptr{Cvoid}),
        HCTX[], KEY, length(KEY), EVP, C_NULL) == 1 || error("HMAC_Init_ex")
end
function hctx!(mac)
    ctx = HCTX[]
    ccall((:HMAC_Init_ex, CRYPTO), Cint, (Ptr{Cvoid}, Ptr{Cvoid}, Cint, Ptr{Cvoid}, Ptr{Cvoid}), ctx, C_NULL, 0, C_NULL, C_NULL)
    GC.@preserve TOKEN ccall((:HMAC_Update, CRYPTO), Cint, (Ptr{Cvoid}, Ptr{UInt8}, Csize_t), ctx, TOKEN, MSGLEN)
    GC.@preserve mac ccall((:HMAC_Final, CRYPTO), Cint, (Ptr{Cvoid}, Ptr{UInt8}, Ptr{Cuint}), ctx, mac, C_NULL)
end

# 3. SHA-256 states after the inner and outer key pads, copied per call (SHA256_CTX is 112 bytes)
const CTXSZ = 112
const INNER = zeros(UInt8, CTXSZ); const OUTER = zeros(UInt8, CTXSZ); const WORK = zeros(UInt8, CTXSZ)
const IH = zeros(UInt8, 32)
function pads_init()
    key = zeros(UInt8, 64); copyto!(key, KEY)                   # keys up to 64 bytes are used as is
    for (state, pad_byte) in ((INNER, 0x36), (OUTER, 0x5c))
        pad = key .⊻ pad_byte
        ccall((:SHA256_Init, CRYPTO), Cint, (Ptr{UInt8},), state)
        ccall((:SHA256_Update, CRYPTO), Cint, (Ptr{UInt8}, Ptr{UInt8}, Csize_t), state, pad, 64)
    end
end
function pads!(mac)
    copyto!(WORK, INNER)
    GC.@preserve WORK TOKEN ccall((:SHA256_Update, CRYPTO), Cint, (Ptr{UInt8}, Ptr{UInt8}, Csize_t), WORK, TOKEN, MSGLEN)
    GC.@preserve WORK ccall((:SHA256_Final, CRYPTO), Cint, (Ptr{UInt8}, Ptr{UInt8}), IH, WORK)
    copyto!(WORK, OUTER)
    GC.@preserve WORK ccall((:SHA256_Update, CRYPTO), Cint, (Ptr{UInt8}, Ptr{UInt8}, Csize_t), WORK, IH, 32)
    GC.@preserve WORK mac ccall((:SHA256_Final, CRYPTO), Cint, (Ptr{UInt8}, Ptr{UInt8}), mac, WORK)
end

# whole verify_jwt as the server runs it (decode, HMAC, JSON, exp)
function verify!(mac)
    status, uid = JR.verify_jwt(TOKEN, 1, length(TOKEN), time())
    status == JR.AUTH_OK || error("verify_jwt: $status")
    uid
end

function bench(name, sign!, ref)
    mac = zeros(UInt8, 32)
    sign!(mac)
    ref === nothing || mac == ref || error("$name: MAC differs")
    for _ in 1:10_000; sign!(mac); end
    bytes0 = Base.gc_bytes()
    seconds = @elapsed for _ in 1:CALLS; sign!(mac); end
    bytes = Base.gc_bytes() - bytes0
    println(rpad(name, 12), lpad(string(round(seconds / CALLS * 1e9, digits = 0)), 6), " ns/call   ", bytes ÷ CALLS, " B/call")
    mac
end

JR.init_jwt(String(copy(KEY)))
hctx_init(); pads_init()
println("token $(length(TOKEN)) B, signed part $MSGLEN B, $CALLS calls each")
for round in 1:3
    println("-- round $round")
    ref = bench("oneshot", oneshot!, nothing)
    bench("hmac_ctx", hctx!, ref)
    bench("pads", pads!, ref)
    bench("verify_jwt", verify!, nothing)
end
