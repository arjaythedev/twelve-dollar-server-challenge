#!/usr/bin/env bash
# Fails when the source uses a private part of SQLite that is denied below, or assigns to a SQLite structure.
#   bash check_strict_api.sh [file]
# 1. No call or macro on the deny list below and no sqlite3 connection fields. These page reads are allowed:
#    getAndInitPage, releasePageNotNull, findCell, findCellPastPtr and get4byte.
# 2. check_no_sqlite_writes.sh in strict mode: no assignment to a member of anything but this file's own structures.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
file=${1:-$here/btreedb.c}
STRICT=1 bash "$here/check_no_sqlite_writes.sh" "$file"
# Code only: comments and string literals removed.
code=$(awk '
    BEGIN { incomment = 0 }
    {
        line = $0
        out = ""
        while (length(line) > 0) {
            if (incomment) {
                i = index(line, "*/")
                if (i == 0) { line = ""; break }
                line = substr(line, i + 2); incomment = 0
            } else {
                i = index(line, "/*"); j = index(line, "//")
                if (j > 0 && (i == 0 || j < i)) { out = out substr(line, 1, j - 1); line = ""; break }
                if (i == 0) { out = out line; line = ""; break }
                out = out substr(line, 1, i - 1); line = substr(line, i + 2); incomment = 1
            }
        }
        gsub(/"([^"\\]|\\.)*"/, "\"\"", out)
        print NR ": " out
    }' "$file")
deny_calls='moveTo[A-Za-z]*|getCellInfo|btreeParseCell[A-Za-z]*|btreeNext|btreePrevious|btreeLast|btreeGetPage|btreeInitPage|getPageNormal|getPageMMap|accessPayload|saveCursorPosition|restoreCursorPosition|get2byte[A-Za-z]*|put2byte|put4byte|sqlite3Pager[A-Z][A-Za-z]*|sqlite3BtreeCursor[A-Za-z]*|sqlite3PcachePage[A-Za-z]*|sqlite3Vdbe[A-Za-z]*|sqlite3Get[A-Za-z]*|sqlite3Put[A-Za-z]*|ENC|DbPage|xParseCell|xCellSize|sqlite3BtreeInsert|sqlite3BtreeDelete|sqlite3BtreeData'
deny_fields='->(pPager|pgnoRoot|curPagerFlags|info|curFlags|pDfltColl|pSchema|aDb|nAllField|aColl|aSortFlags)\b|\.(info|curFlags)\b'
bad=$(printf '%s\n' "$code" | grep -n -E -e "\b($deny_calls)\b|$deny_fields" || true)
if [ -n "${bad//[$'\n ']/}" ]; then
    echo "check_strict_api: use of SQLite internals outside the allowed set in $file:" >&2
    echo "$bad" >&2
    exit 1
fi
echo "check_strict_api: ok ($file)"
