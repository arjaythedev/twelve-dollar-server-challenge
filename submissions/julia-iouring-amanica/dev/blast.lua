-- GEN=blast: the bench/load.js request mix with no think time (closed loop, max throughput).
-- Per simulated user loop: GET /feed, GET /posts/:id (an id from a recent feed), 15% like, 2% create,
-- so the weights are 1 : 1 : 0.15 : 0.02. Each wrk connection is one "user" with no pauses.
local tokens, names, ids, nids = {}, {}, {}, 0

-- Every wrk thread has its own Lua state (and so does each wrk process's main thread): with all ~4.8 MB of
-- tokens in each, they took ~2/3 of the generator's memory at 50k users. So each state keeps a random sample
-- (reservoir) of KEEP users; across a run's many threads, the sampled users still cover the seed.
local KEEP = 1000

function init(args)
  math.randomseed(os.time() + tonumber(tostring({}):match("0x(%x+)") or "0", 16) % 100000)
  local file = assert(io.open("/seed/tokens.json"))
  local text = file:read("*a"); file:close()
  local seen = 0
  for name, tok in text:gmatch('"username":"([^"]+)","token":"([^"]+)"') do
    seen = seen + 1
    local slot = seen <= KEEP and seen or math.random(seen)
    if slot <= KEEP then tokens[slot] = tok; names[slot] = name end
  end
  text = nil
  collectgarbage("collect")
  assert(#tokens > 0, "no tokens parsed from /seed/tokens.json")
end

local function some_id()
  if nids == 0 then return "500000" end
  return ids[math.random(nids)]
end

function request()
  local pick = math.random() * 2.17
  if pick < 1 or nids == 0 then
    return wrk.format("GET", "/feed")
  elseif pick < 2 then
    return wrk.format("GET", "/posts/" .. some_id())
  end
  local user = math.random(#tokens)
  local headers = { ["Authorization"] = "Bearer " .. tokens[user] }
  if pick < 2.15 then
    return wrk.format("POST", "/posts/" .. some_id() .. "/like", headers)
  end
  headers["Content-Type"] = "application/json"
  return wrk.format("POST", "/posts", headers,
    string.format('{"body":"%s says hi at %d (blast %d)"}', names[user], os.time(), math.random(1e9)))
end

function response(status, headers, body)
  if status == 200 and body:sub(1, 10) == '{"posts":[' then
    local count = 0
    for id in body:gmatch('{"id":(%d+)') do count = count + 1; ids[count] = id end
    if count > 0 then nids = count end
  end
end

function done(summary, lat, req)
  io.write(string.format(
    'BLAST_JSON {"requests":%d,"duration_us":%d,"err_status":%d,"err_connect":%d,"err_read":%d,' ..
    '"err_write":%d,"err_timeout":%d,"p50_us":%d,"p95_us":%d,"p99_us":%d,"max_us":%d,"mean_us":%.1f}\n',
    summary.requests, summary.duration, summary.errors.status, summary.errors.connect, summary.errors.read, summary.errors.write,
    summary.errors.timeout, lat:percentile(50), lat:percentile(95), lat:percentile(99), lat.max, lat.mean))
  -- 200 latency quantiles (0.5% steps), so several wrk shards can be merged (GEN=users)
  local quantiles = {}
  for step = 1, 200 do quantiles[step] = string.format("%d", lat:percentile(step * 0.5)) end
  io.write('BLAST_Q [' .. table.concat(quantiles, ",") .. ']\n')
end
