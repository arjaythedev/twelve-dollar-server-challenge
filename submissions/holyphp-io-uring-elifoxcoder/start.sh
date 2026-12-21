#!/usr/bin/env bash
# Runs the HolyPHP v2 Round-3 challenge server in the foreground.
# Reads SQLITE_PATH, JWT_SECRET, HOST, and PORT from the environment per SPEC.md.
set -euo pipefail

# Multi-ring direct-descriptor io_uring (6 rings x 65,535 slots = ~393k sockets)
export HPHP_DIRECT="${HPHP_DIRECT:-1}"
export HPHP_RINGS="${HPHP_RINGS:-6}"
export HPHP_LISTENERS="${HPHP_LISTENERS:-8}"

# Zero-copy receive from IOU_PBUF_RING_MMAP provided buffer rings
export HPHP_RECV_ZEROCOPY="${HPHP_RECV_ZEROCOPY:-1}"

# Bounded accept queue with single-ring handover & 16 KiB SO_RCVBUF
export HPHP_ACCEPT_DEPTH="${HPHP_ACCEPT_DEPTH:-512}"
export HPHP_ACCEPT_HANDOVER="${HPHP_ACCEPT_HANDOVER:-1}"
export HPHP_SOCKET_BUFFERS="${HPHP_SOCKET_BUFFERS:-1}"
export HPHP_SOCKET_RCVBUF="${HPHP_SOCKET_RCVBUF:-16384}"
export HPHP_SOCKET_SNDBUF="${HPHP_SOCKET_SNDBUF:-0}"

# submit_and_flush-first multi-ring loop / fair rotating reap / SLO salvage / self-healing QUICKACK
export HPHP_DEFER_ALL="${HPHP_DEFER_ALL:-1}"
export HPHP_DRAIN_RR="${HPHP_DRAIN_RR:-1}"
export HPHP_SLO_SALVAGE="${HPHP_SLO_SALVAGE:-1}"
export HPHP_SELF_HEAL_QA="${HPHP_SELF_HEAL_QA:-1}"
export HPHP_RING0_WAIT="${HPHP_RING0_WAIT:-1}"
export HPHP_RING0_BUSY="${HPHP_RING0_BUSY:-1}"
export HPHP_SQ_FLUSH_GETEVENTS="${HPHP_SQ_FLUSH_GETEVENTS:-0}"
export HPHP_ANSWER_BUDGET="${HPHP_ANSWER_BUDGET:-192}"
export HPHP_BATCH_N="${HPHP_BATCH_N:-256}"
export HPHP_BATCH_US="${HPHP_BATCH_US:-1000}"

# Storage & 2 GB memory-wall immunity:
# - Breakthrough #1: Custom SQLITE_CONFIG_PCACHE2 direct-mapped L2 + L1 bitset CLOCK over 50 MiB THP slab
# - Breakthrough #3: 2 MiB anonymous THP .text.hot mremap (scripts/hot.lds)
# - unix-excl + WAL commit coalescing + streaming PASSIVE checkpointer (sync_file_range + DONTNEED)
export HPHP_MLOCK="${HPHP_MLOCK:-1}"
export HPHP_THP_TEXT="${HPHP_THP_TEXT:-1}"
export HPHP_CUSTOM_PCACHE2="${HPHP_CUSTOM_PCACHE2:-1}"
export HPHP_SQLITE_VFS="${HPHP_SQLITE_VFS-unix-excl}"
export HPHP_SQLITE_WAL_COALESCE="${HPHP_SQLITE_WAL_COALESCE:-1}"
export HPHP_BG_CHECKPOINT="${HPHP_BG_CHECKPOINT:-1}"
export HPHP_CKPT_RESTART="${HPHP_CKPT_RESTART:-1}"
export HPHP_CKPT_NICE="${HPHP_CKPT_NICE:-19}"
export HPHP_CKPT_FRAMES="${HPHP_CKPT_FRAMES:-8000}"
export HPHP_CKPT_HOLD_FRAMES="${HPHP_CKPT_HOLD_FRAMES:-32768}"
export HPHP_CKPT_FORCE_FRAMES="${HPHP_CKPT_FORCE_FRAMES:-0}"
export HPHP_SQLITE_PCACHE_SLOTS="${HPHP_SQLITE_PCACHE_SLOTS:-11872}"
export HPHP_SQLITE_CACHE_PAGES="${HPHP_SQLITE_CACHE_PAGES:-11856}"
export HPHP_WALKICK_MB="${HPHP_WALKICK_MB:-2}"
export HPHP_DBDROP_MS="${HPHP_DBDROP_MS:-2000}"
export HPHP_SQLITE_WARM="${HPHP_SQLITE_WARM:-1}"

# B-tree read fast paths (pure sqlite3Btree* read APIs, zero cross-request caching)
export HPHP_BT_MULTI_CURSORS="${HPHP_BT_MULTI_CURSORS:-1}"
export HPHP_FEED_TAIL_BATCH="${HPHP_FEED_TAIL_BATCH:-1}"

# Durable group commit write window (WWIN) & batch cap
export HPHP_WRITE_GROUP_MS="${HPHP_WRITE_GROUP_MS:-8}"
export HPHP_WRITE_BATCH_CAP="${HPHP_WRITE_BATCH_CAP:-192}"

# Keep-alive idle timeout (spec requires >= 65s)
export HPHP_IDLE_TIMEOUT="${HPHP_IDLE_TIMEOUT:-90}"

exec "$(dirname "$0")/bin/server"
