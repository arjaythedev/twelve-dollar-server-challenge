#!/usr/bin/env bash
# Fails if btreedb.c assigns to a field of a SQLite structure (BtCursor, MemPage, Btree,
# Pager, ...). The module may read SQLite's structures and call SQLite's functions; it must
# not write SQLite's internal state itself (challenge ruling 8).
# Usage: bash check_no_sqlite_writes.sh [file]
set -euo pipefail
file=${1:-$(dirname "$0")/btreedb.c}
# Writes through a pointer or a member access: x->f = v, x.f |= v, x->f++, ++x->f, x->a[i] = v.
write='((->|\.)[A-Za-z_][A-Za-z_0-9]*(\[[^]]*\])*[[:space:]]*([-+*/%|&^]|<<|>>)?=[^=])|((->|\.)[A-Za-z_][A-Za-z_0-9]*(\[[^]]*\])*(\+\+|--))|((\+\+|--)[A-Za-z_][A-Za-z_0-9]*(->|\.))'
# Allowed: this module's own structures (c: Conn, o: Out, hit: Hit), the local argument records
# key and probe that are passed to sqlite3BtreeIndexMoveto, and filling in the collations and
# sort flags of a KeyInfo that this module itself allocated with sqlite3KeyInfoAlloc (the only
# way to describe an index to sqlite3BtreeCursor).
ours='^[0-9]+:[[:space:]]*(c|o|hit)->|^[0-9]+:[[:space:]]*(key|probe)\.|^[0-9]+:#define LIT\(|k->(aColl|aSortFlags)\[|int slot = c->cache_next\+\+'
# STRICT=1 (btreedb_strict.c): the KeyInfo is used as allocated, so its collation and sort flags
# are not written either.
if [ "${STRICT:-0}" = 1 ]; then
    ours='^[0-9]+:[[:space:]]*(c|o|hit)->|^[0-9]+:[[:space:]]*(key|probe)\.|^[0-9]+:#define LIT\(|int slot = c->cache_next\+\+'
fi
bad=$(sed -e 's://.*$::' -e 's:/\*.*\*/::' "$file" | grep -n -E "$write" | grep -v -E "$ours" || true)
if [ -n "$bad" ]; then
    echo "check_no_sqlite_writes: possible write to SQLite state in $file:" >&2
    echo "$bad" >&2
    exit 1
fi
echo "check_no_sqlite_writes: ok ($file)"
