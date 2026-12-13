module JuliaRaw

# Dev-only instrumentation, fixed when the module is loaded (JR_DEBUG=1, set by dev/ct.sh --debug).
# With it off, every `@dbg expr` expands to `nothing`: the compiled server contains no debug code at all,
# not even a branch. (The ahead-of-time build, src/app.jl, bakes the value in at build time.)
const DEBUG = get(ENV, "JR_DEBUG", "") == "1"
const AOT = Base.JLOptions().trim != 0      # true in the build made by src/app.jl (fixed at build time)
const VERSION_STR = string(VERSION)
macro dbg(ex)
    DEBUG ? esc(ex) : nothing
end

# A log line straight to fd 1 (unbuffered, so nothing to flush): `stdout` is typed as an abstract IO,
# which the trimmed build can't dispatch on.
function logln(msg::String)
    line = msg * "\n"
    GC.@preserve line ccall(:write, Cssize_t, (Cint, Ptr{UInt8}, Csize_t), 1, line, sizeof(line))
    nothing
end

include("prof.jl")
include("buf.jl")
include("json.jl")
include("jwt.jl")
include("db.jl")
include("http.jl")
include("handlers.jl")
include("epoll.jl")
include("uring.jl")

function main()
    START[] = time()
    path = get(ENV, "SQLITE_PATH", "")
    isempty(path) && error("SQLITE_PATH is not set")
    init_jwt(get(ENV, "JWT_SECRET", "twelve-dollar-challenge"))
    db_open(path)
    host = get(ENV, "HOST", "0.0.0.0")
    port = parse(Int, get(ENV, "PORT", "80"))
    lfd = listen_tcp(host, port)
    logln("memory: total=$(Sys.total_memory() >> 20)MB free=$(Sys.free_memory() >> 20)MB")
    # JR_TRANSPORT (from TRANSPORT in config.sh, exported by start.sh): uring, epoll, or auto = io_uring
    # when the kernel allows it (seccomp, old kernel), else epoll.
    want = get(ENV, "JR_TRANSPORT", "auto")
    uring = nothing
    if want != "epoll"
        uring = try
            uring_init(lfd)
        catch err
            want == "uring" && rethrow()
            msg = err isa ErrorException && err.msg isa String ? err.msg::String : "setup failed"
            logln("io_uring unavailable ($msg): using epoll")
            nothing
        end
    end
    writer = uring !== nothing && w_start(path)
    ckpt = uring !== nothing && ckpt_start(path)
    # built in steps: one long string(...) or a*b*c*... call widens to Any (not trimmable)
    banner = "julia-iouring_btree-amanica julia=" * VERSION_STR
    banner *= AOT ? " build=aot " : " build=jit "
    banner *= BTREE ? "backend=btree " : "backend=sql "
    banner *= "transport=$(uring === nothing ? "epoll" : "uring") ckpt=$(ckpt ? "thread" : "auto") "
    banner *= "hold_pages=$(ckpt ? HOLD_PAGES : 0) writer=$(writer ? 1 : 0) "
    banner *= "group=$(uring !== nothing && GROUP && !writer ? 1 : 0) feed=$(FEED_RANGE ? "range" : "plain") "
    banner *= "debug=$(DEBUG ? 1 : 0) listening on $host:$port"
    logln(banner)
    uring === nothing ? serve(lfd) : serve_uring(uring)
end

end # module
