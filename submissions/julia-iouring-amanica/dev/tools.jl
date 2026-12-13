# Dev tools for dev/ct.sh (run on the host, in the dev/ project environment: JSON.jl).
#
#   julia dev/tools.jl record <run dir> <generator exit code> <csv>
#       Turns one run's raw output (results/<run>/) into a row of stress-results.csv and a console line.
#       env: GEN DEBUG LABEL NOTES CPUS MEM VUS RAMP DUR COMMIT
#       Exit status 0 = the run passed the scoring thresholds (p95 < 500 ms, p99 < 1 s, errors < 1%).
#   julia dev/tools.jl report <csv> <README.md>
#       Rewrites the progress section of README.md (between the results markers): one line per change
#       (LABEL, in the order first measured). Labels starting with "probe" or "smoke" are skipped.

using Printf, Dates, JSON

const COLUMNS = ["timestamp", "commit", "label", "gen", "debug", "julia", "backend", "transport", "cpus", "mem",
    "vus", "ramp", "duration", "requests", "req_s", "est_users", "p95_ms", "p99_ms", "max_ms",
    "err_pct", "pass", "failed_on", "srv_cpu_avg", "srv_cpu_max", "srv_main_avg", "srv_main_sys_avg", "srv_runq_avg", "srv_runq_max",
    "srv_thr_avg", "loop_wait_pct", "srv_rss_peak_mb",
    "srv_cgmem_peak_mb", "srv_conns_peak", "alloc_b_per_req", "gc_ms", "gc_max_pause_ms", "gen_mem_peak",
    "boot_ms", "notes"]
const RENAMED = Dict("k6_mem_peak" => "gen_mem_peak")
const USERS_PER_REQ_S = 10.6     # leaderboard: 310k users <-> 29.3k req/s
const BASE_FDS = 23              # fds julia holds without connections (measured: 60,000 users -> 60,023 fds)

# ---------------------------------------------------------------- small helpers

readall(path) = isfile(path) ? read(path, String) : ""
fmt(value, digits = 3) = value === nothing ? "" : Printf.format(Printf.Format("%.$(digits)f"), value)
kv(line) = Dict(pair[1] => pair[2] for pair in eachmatch(r"(\w+)=(\S+)", line))
function median(values)
    sorted = sort(values); count = length(sorted)
    isodd(count) ? sorted[(count+1)÷2] : (sorted[count÷2] + sorted[count÷2+1]) / 2
end
function commas(value::Real)                  # 12345.6 -> "12,346"
    digits = string(round(Int, value))
    neg = startswith(digits, "-"); neg && (digits = digits[2:end])
    parts = [digits[max(1, last - 2):last] for last in length(digits):-3:1]
    (neg ? "-" : "") * join(reverse(parts), ",")
end

# Our CSV never needs quoting: dev/ct.sh replaces commas in free text with ';'.
function read_csv(path)
    isfile(path) || return Dict{String,String}[]
    lines = filter(!isempty, readlines(path))
    isempty(lines) && return Dict{String,String}[]
    hdr = [get(RENAMED, name, name) for name in split(lines[1], ',')]
    [Dict{String,String}(name => String(value) for (name, value) in zip(hdr, split(line, ','; limit = length(hdr))))
     for line in lines[2:end]]
end
function write_csv(path, rows)
    open(path, "w") do io
        println(io, join(COLUMNS, ','))
        for row in rows
            println(io, join((replace(get(row, col, ""), ',' => ';') for col in COLUMNS), ','))
        end
    end
end

# ---------------------------------------------------------------- record

function record(out, rc, csv_path)
    env(name, default = "") = get(ENV, name, default)
    gen = env("GEN", "k6")
    row = Dict{String,String}(col => "" for col in COLUMNS)
    merge!(row, Dict("timestamp" => Dates.format(now(UTC), "yyyy-mm-ddTHH:MM:SSZ"), "commit" => env("COMMIT"),
        "label" => env("LABEL"), "gen" => gen, "debug" => env("DEBUG", "0"), "cpus" => env("CPUS"), "mem" => env("MEM"),
        "vus" => env("VUS"), "ramp" => gen == "blast" ? "" : env("RAMP"), "duration" => env("DUR"), "notes" => env("NOTES")))
    ok = false
    failed = String[]
    connect_errs = 0                          # wrk: failed connects (users that never got in)

    if gen == "k6"
        metrics = try
            JSON.parse(readall(joinpath(out, "summary.json")))["metrics"]
        catch
            nothing
        end
        if metrics !== nothing
            dur, fail = get(metrics, "http_req_duration", Dict()), get(metrics, "http_req_failed", Dict())
            reqs = get(metrics, "http_reqs", Dict())
            row["requests"] = haskey(reqs, "count") ? string(round(Int, reqs["count"])) : ""
            row["req_s"] = fmt(get(reqs, "rate", nothing), 1)
            row["p95_ms"] = fmt(get(dur, "p(95)", nothing)); row["p99_ms"] = fmt(get(dur, "p(99)", nothing))
            row["max_ms"] = fmt(get(dur, "max", nothing), 1)
            row["err_pct"] = haskey(fail, "value") ? fmt(100 * fail["value"]) : ""
            for metric in ("http_req_duration", "http_req_failed"),
                (threshold, crossed) in get(get(metrics, metric, Dict()), "thresholds", Dict())
                crossed === true && push!(failed, threshold)
            end
            ok = rc == 0
        else
            push!(failed, "k6 exit $rc")
        end
    else                                      # blast / users: one or more wrk shards
        files = sort(filter(name -> occursin(r"^shard-\d+\.txt$", name), readdir(out)),
                     by = name -> parse(Int, match(r"\d+", name).match))
        files = isempty(files) ? [joinpath(out, "wrk.txt")] : joinpath.(out, files)
        shards = Tuple{Any,Any}[]                 # (summary, quantiles) per shard
        for file in files
            text = readall(file)
            summaries = collect(eachmatch(r"BLAST_JSON (\{.*\})", text))
            quantile_lines = collect(eachmatch(r"BLAST_Q (\[.*\])", text))
            isempty(summaries) || push!(shards, (JSON.parse(summaries[end][1]),
                                                 isempty(quantile_lines) ? nothing : JSON.parse(quantile_lines[end][1])))
        end
        if !isempty(shards)
            errkeys = ("err_status", "err_connect", "err_read", "err_write", "err_timeout")
            reqs = sum(summary["requests"] for (summary, _) in shards)
            errs = sum(summary[key] for (summary, _) in shards for key in errkeys)
            connect_errs = sum(summary["err_connect"] for (summary, _) in shards)
            rps = sum(summary["requests"] / (summary["duration_us"] / 1e6)
                      for (summary, _) in shards if summary["duration_us"] > 0; init = 0.0)
            function pct(percent)         # merged quantile: each shard's 200 quantiles weighted by its request count
                samples = sort([(Float64(latency), summary["requests"] / 200)
                                for (summary, quantiles) in shards if quantiles !== nothing for latency in quantiles])
                isempty(samples) && return maximum(summary[percent == 95 ? "p95_us" : "p99_us"] for (summary, _) in shards)
                target, acc = sum(last.(samples)) * percent / 100, 0.0
                for (latency, weight) in samples
                    acc += weight
                    acc >= target && return latency
                end
                samples[end][1]
            end
            p95, p99 = pct(95) / 1000, pct(99) / 1000
            err = 100 * errs / max(reqs + connect_errs, 1)
            row["requests"] = string(round(Int, reqs)); row["req_s"] = fmt(rps, 1)
            row["p95_ms"] = fmt(p95); row["p99_ms"] = fmt(p99)
            row["max_ms"] = fmt(maximum(summary["max_us"] for (summary, _) in shards) / 1000, 1); row["err_pct"] = fmt(err)
            row["est_users"] = gen == "blast" ? string(round(Int, rps * USERS_PER_REQ_S)) : ""
            p95 >= 500 && push!(failed, "p(95)<500")
            p99 >= 1000 && push!(failed, "p(99)<1000")
            err >= 1 && push!(failed, "errors<1%")
            length(shards) < length(files) && push!(failed, "$(length(files) - length(shards)) shard(s) without results")
            ok = isempty(failed) && reqs > 0
        else
            push!(failed, "wrk exit $rc")
        end
    end
    row["pass"] = ok ? "1" : "0"
    row["failed_on"] = join(failed, " ")

    # host-side samples (dev/ct.sh sampler)
    cpu, cg, rss, genmem, fds = Int[], Int[], Int[], Float64[], Int[]
    mainc, runq, thr = Int[], Int[], Int[]           # per window, paired with cpu
    sysc = Int[]                                      # main thread's kernel share (runs since 2026-11-10)
    for line in eachline(IOBuffer(readall(joinpath(out, "stats.log"))))
        sample = kv(line)
        if haskey(sample, "cpu")
            push!(cpu, parse(Int, sample["cpu"])); push!(cg, parse(Int, sample["cgmem_mb"]))
            push!(rss, parse(Int, sample["rss_mb"]))
            haskey(sample, "fds") && push!(fds, parse(Int, sample["fds"]))
            haskey(sample, "main") && (push!(mainc, parse(Int, sample["main"])); push!(runq, parse(Int, sample["runq"]));
                                       push!(thr, parse(Int, sample["thr"])))
            haskey(sample, "sys") && push!(sysc, parse(Int, sample["sys"]))
        end
        mem = match(r"^([\d.]+)([kMG]?B)", get(sample, "genmem", ""))
        mem === nothing ||
            push!(genmem, parse(Float64, mem[1]) * Dict("B" => 1e-6, "kB" => 1e-3, "MB" => 1.0, "GB" => 1e3)[mem[2]])
    end
    busy = filter(>(2), cpu); isempty(busy) && (busy = cpu)
    log = readall(joinpath(out, "server.log"))
    info = occursin("listening", log) ? kv(last(first(split(log, "listening")), 300)) : Dict{String,String}()
    row["julia"] = get(info, "julia", ""); row["backend"] = get(info, "backend", ""); row["transport"] = get(info, "transport", "")
    isempty(busy) || (row["srv_cpu_avg"] = string(round(Int, sum(busy) / length(busy))))
    isempty(cpu) || (row["srv_cpu_max"] = string(maximum(cpu)))
    if !isempty(mainc)                      # averaged over the same busy windows as srv_cpu_avg
        busy_idx = [idx for idx in eachindex(cpu) if cpu[idx] > 2]; isempty(busy_idx) && (busy_idx = collect(eachindex(cpu)))
        avg(values) = string(round(Int, sum(values[busy_idx]) / length(busy_idx)))
        row["srv_main_avg"] = avg(mainc); row["srv_runq_avg"] = avg(runq)
        length(sysc) == length(cpu) && (row["srv_main_sys_avg"] = avg(sysc))
        # (not the last sample: the throttling counter jumps while the container shuts down)
        thr_idx = filter(!=(length(thr)), busy_idx)
        row["srv_thr_avg"] = isempty(thr_idx) ? "0" : string(round(Int, sum(thr[thr_idx]) / length(thr_idx)))
        row["srv_runq_max"] = string(maximum(runq))
    end
    isempty(rss) || (row["srv_rss_peak_mb"] = string(maximum(rss)))
    isempty(cg) || (row["srv_cgmem_peak_mb"] = string(maximum(cg)))
    isempty(genmem) || (row["gen_mem_peak"] = @sprintf("%.0fMB", maximum(genmem)))
    boot = match(r"boot_ms=(\d+)", log); boot === nothing || (row["boot_ms"] = boot[1])

    # allocation / GC from the server's "stats" lines (--debug); only windows with real load count
    stats = [kv(line) for line in split(log, '\n') if startswith(line, "stats ")]
    loaded = filter(window -> parse(Int, get(window, "reqs", "0")) >= 1000, stats)
    if !isempty(loaded)
        per = sort([parse(Int, window["alloc_per_req"]) for window in loaded])
        row["alloc_b_per_req"] = string(per[length(per)÷2+1])
        row["gc_ms"] = string(sum(parse(Int, window["gc_ms"]) for window in stats))
        row["gc_max_pause_ms"] = string(maximum(parse(Int, window["max_pause_ms"]) for window in stats))
        loop_wait = sort([parse(Int, window["loop_wait_pct"]) for window in loaded if haskey(window, "loop_wait_pct")])
        isempty(loop_wait) || (row["loop_wait_pct"] = string(loop_wait[length(loop_wait)÷2+1]))
    end

    # open connections (--debug): epoll sockets are fds (julia's fds minus the ones it holds anyway); io_uring
    # sockets are direct descriptors, not fds, so they come from the server's own stats lines
    conns = if row["transport"] == "uring"
        counts = [parse(Int, window["conns"]) for window in stats if haskey(window, "conns")]
        isempty(counts) ? nothing : maximum(counts)
    else
        isempty(fds) ? nothing : maximum(fds) - BASE_FDS
    end
    conns === nothing || (row["srv_conns_peak"] = string(max(conns, 0)))
    nv = tryparse(Int, row["vus"])
    if gen == "users" && conns !== nothing && nv !== nothing && nv > 0 && conns < 0.99 * nv
        ok = false; row["pass"] = "0"
        row["failed_on"] = strip(row["failed_on"] * " only $(max(conns, 0)) of $nv users connected")
    end
    # Without the server-side count (no --debug, or another entry in calibration): users whose connect failed
    # send no requests, so they barely dent the error rate; k6 would count all their requests as failed.
    if gen == "users" && conns === nothing && nv !== nothing && nv > 0 && connect_errs > 0.001 * nv
        ok = false; row["pass"] = "0"
        row["failed_on"] = strip(row["failed_on"] * " $connect_errs connect errors (> 0.1% of $nv users)")
    end

    rows = read_csv(csv_path)
    for old in rows
        isempty(get(old, "gen", "")) && (old["gen"] = "k6")
        isempty(get(old, "debug", "")) && (old["debug"] = "1")   # runs before the flag existed sampled everything
    end
    push!(rows, row)
    write_csv(csv_path, rows)

    what = gen == "blast" ? "connections" : "users"
    println("   ", ok ? "PASS" : "FAIL", "  $gen $(row["vus"]) $what  boot=$(row["boot_ms"])ms req/s=$(row["req_s"])",
        isempty(row["est_users"]) ? "" : " (~$(row["est_users"]) users)",
        " p95=$(row["p95_ms"])ms p99=$(row["p99_ms"])ms err=$(row["err_pct"])%",
        " cpu avg/max=$(row["srv_cpu_avg"])/$(row["srv_cpu_max"])% loop on-cpu=$(row["srv_main_avg"])%",
        isempty(get(row, "srv_main_sys_avg", "")) ? "" : " (kernel $(row["srv_main_sys_avg"])%)",
        " runq=$(row["srv_runq_avg"])%",
        " throttled=$(row["srv_thr_avg"])% loop-wait=$(row["loop_wait_pct"])% rss=$(row["srv_rss_peak_mb"])MB",
        " conns=$(row["srv_conns_peak"]) alloc/req=$(row["alloc_b_per_req"])B gc=$(row["gc_ms"])ms",
        " $gen=$(row["gen_mem_peak"]) $(row["failed_on"])")
    gen == "users" && conns === nothing &&
        println("   note: connections not counted (run with --debug to check that every user connected)")
    !ok && !isempty(cpu) && maximum(cpu) < 85 &&
        println("   note: server CPU never above 85%: the limit may be the load generator, the host or a connection limit, not the server")
    ok ? 0 : 1
end

# ---------------------------------------------------------------- report

function report(csv_path, readme_path)
    rows = read_csv(csv_path)
    steps = String[]
    best = Dict{String,Dict{String,Any}}()
    blast_runs = Dict{String,Vector{Float64}}()
    for run in rows
        label = run["label"]
        any(prefix -> startswith(lowercase(label), prefix), ("probe", "smoke")) && continue   # measurements, not changes
        haskey(best, label) || (push!(steps, label); best[label] = Dict{String,Any}("k6" => nothing, "users" => nothing, "blast" => nothing))
        run["pass"] == "1" || continue
        gen = isempty(get(run, "gen", "")) ? "k6" : run["gen"]
        if gen == "blast"                     # blast varies ~10% run to run: keep all, take the median
            push!(get!(blast_runs, label, Float64[]), parse(Float64, run["req_s"]))
            continue
        end
        vus = parse(Int, run["vus"])
        top = best[label]
        if top[gen] === nothing || vus > top[gen] || (vus == top[gen] && gen == "users")
            top[gen] = vus
            gen == "users" && (top["rss"] = get(run, "srv_rss_peak_mb", ""))
        end
    end
    for (label, req_rates) in blast_runs
        best[label]["blast"] = median(req_rates); best[label]["nblast"] = length(req_rates)
    end
    delta(cur, prev) = cur === nothing || prev === nothing ? "" : @sprintf(" (%+.0f%%)", 100 * (cur - prev) / prev)

    lines = ["Best local result per change. Raw runs: [stress-results.csv](stress-results.csv); how to run: above.",
        "Blast req/s (max throughput at 1 CPU): median of the passing runs (they vary ~10%), with % change against the",
        "previous change and the number of runs. Changes under ~10% are noise unless they repeat.",
        "k6 / wrk users = highest passing run (not always a full ladder). k6 is capped near 20k users on this host;",
        "wrk users (`GEN=users`, think time per connection) are cheap, so they reach the connection limits.", "",
        "| change | k6 users | wrk users (server RSS) | blast req/s |", "|---|--:|--:|--:|"]
    prev = Dict{String,Any}("k6" => nothing, "users" => nothing, "blast" => nothing)
    for label in steps
        top = best[label]
        k6 = top["k6"] === nothing ? "–" : commas(top["k6"])
        users = top["users"] === nothing ? "–" : "$(commas(top["users"])) ($(isempty(get(top, "rss", "")) ? "?" : top["rss"]) MB)"
        blast = top["blast"] === nothing ? "–" : "$(commas(top["blast"]))$(delta(top["blast"], prev["blast"])), n=$(get(top, "nblast", 1))"
        push!(lines, "| $label | $k6 | $users | $blast |")
        for gen in ("k6", "users", "blast")
            top[gen] === nothing || (prev[gen] = top[gen])
        end
    end

    readme = read(readme_path, String)
    begin_mark, end_mark = "<!-- results:begin -->", "<!-- results:end -->"
    block = begin_mark * "\n" * join(lines, "\n") * "\n" * end_mark
    if occursin(begin_mark, readme)
        readme = first(split(readme, begin_mark)) * block * last(split(readme, end_mark))
    else
        readme = rstrip(readme) * "\n\n## Progress\n\n" * block * "\n"
    end
    write(readme_path, readme)
    println("README.md updated: $(length(steps)) changes from $(length(rows)) runs")
    0
end

# ---------------------------------------------------------------- main

if abspath(PROGRAM_FILE) == @__FILE__
    cmd = isempty(ARGS) ? "" : ARGS[1]
    code = if cmd == "record" && length(ARGS) == 4
        record(ARGS[2], parse(Int, ARGS[3]), ARGS[4])
    elseif cmd == "report" && length(ARGS) == 3
        report(ARGS[2], ARGS[3])
    else
        println(stderr, "usage: julia dev/tools.jl record <run dir> <exit code> <csv> | report <csv> <README.md>")
        2
    end
    exit(code)
end
