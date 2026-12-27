#!/usr/bin/env bash
# For the strict source (btreedb_strict.c): fails when it uses a private part of SQLite that
# is denied below, or assigns to a SQLite structure.
#   bash check_strict_api.sh [file] [default|pure]
# 1. No call or macro on the deny list below and no sqlite3 connection fields. The page reads of
#    find_rows are allowed: getAndInitPage, releasePageNotNull, findCell, findCellPastPtr,
#    get4byte and sqlite3PagerRef.
# 2. check_no_sqlite_writes.sh in strict mode: no assignment to a member of anything but this
#    file's own structures and the local key record, not even to the KeyInfo.
# 3. With "pure" (the -DBT_PURE build) the lines that build is compiled from may not read a field
#    of BtCursor or MemPage either. The #ifndef BT_PURE parts are cut out first.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
file=${1:-$here/btreedb_strict.c}
mode=${2:-default}
STRICT=1 bash "$here/check_no_sqlite_writes.sh" "$file"
# Code only: comments and string literals removed, and for "pure" the BT_PURE view of the file.
code=$(awk -v mode="$mode" '
    BEGIN { incomment = 0; skip = 0 }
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
        if (out ~ /^[ \t]*#[ \t]*ifndef[ \t]+BT_PURE/) { cond = "ifndef"; active = (mode != "pure"); intest = 1; next }
        if (out ~ /^[ \t]*#[ \t]*ifdef[ \t]+BT_PURE/)  { cond = "ifdef";  active = (mode == "pure"); intest = 1; next }
        if (intest && out ~ /^[ \t]*#[ \t]*else/)  { active = !active; next }
        if (intest && out ~ /^[ \t]*#[ \t]*endif/) { intest = 0; active = 1; next }
        if (!intest || active) print NR ": " out
    }' "$file")
deny_calls='moveTo[A-Za-z]*|getCellInfo|btreeParseCell[A-Za-z]*|btreeNext|btreePrevious|btreeLast|btreeGetPage|btreeInitPage|getPageNormal|getPageMMap|accessPayload|saveCursorPosition|restoreCursorPosition|get2byte[A-Za-z]*|put2byte|put4byte|sqlite3Pager([A-QS-Z]|R[a-df-z])[A-Za-z]*|sqlite3PcachePage[A-Za-z]*|sqlite3Vdbe[A-Za-z]*|sqlite3Get[A-Za-z]*|sqlite3Put[A-Za-z]*|ENC|DbPage|xParseCell|xCellSize|sqlite3BtreeInsert|sqlite3BtreeDelete|sqlite3BtreeData|sqlite3BtreeCursorPin|sqlite3BtreeCursorUnpin'
deny_fields='->(pPager|pgnoRoot|curPagerFlags|info|curFlags|pDfltColl|pSchema|aDb|nAllField|aColl|aSortFlags)\b|\.(info|curFlags)\b'
pure_fields='->(pPage|ix|aData|aDataEnd|aDataOfst|aCellIdx|nCell|iPage|aiIdx|apPage|maxLocal|minLocal|leaf|childPtrSize|maskPage|hdrOffset|eState|intKey)\b'
bad=$(printf '%s\n' "$code" | grep -n -E -e "\b($deny_calls)\b|$deny_fields" || true)
if [ "$mode" = pure ]; then
    more=$(printf '%s\n' "$code" | grep -n -E -e "$pure_fields" || true)
    bad="$bad${more:+$'\n'}$more"
fi
if [ -n "${bad//[$'\n ']/}" ]; then
    echo "check_strict_api: use of SQLite internals outside the allowed set in $file ($mode):" >&2
    echo "$bad" >&2
    exit 1
fi
echo "check_strict_api: ok ($file, $mode)"
