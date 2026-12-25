#!/bin/sh
# rom_dump.sh - verified, resumable ROM dump for fx-991DE X via uEASE (Pi Zero).
#
# Each 1 KB chunk is read TWICE and kept only when both reads are byte-identical
# and free of the 00 80 fill signature a dropped link leaves behind.
# If the direct 1 KB request keeps failing, it falls back to reading a wider
# aligned window (2/4/8 KB) that contains the chunk and slicing the 1 KB out;
# this works around addresses where the plain request shape is refused.
# Accepted chunks live in /root/chunks/, so a re-run only fetches what is
# missing.  Final image in /root/rom.bin (0xAA placeholders for misses).
#
# Run:      sh /root/rom_dump.sh
# Detached: nohup sh /root/rom_dump.sh > /root/rom.log 2>&1 &
# Progress: tail -f /root/rom.log   (SSH may lag while it runs)

P="-b gpio --reset-pin 5 --test-pin 13 --clk-low-ns 15 --clk-high-ns 1200"
P2="-b gpio --reset-pin 5 --test-pin 13 --clk-low-ns 30 --clk-high-ns 300"
PW="--password FFFF,FFFF,7379,6771,5961,4753,4143,3137,2329,1719,1113,2307"
cd /root/uEASE-RPi4 || exit 1

ROM=262144
DIR=/root/chunks
CHUNK=1024
TOTAL=$((ROM / CHUNK))
TRIES=12
BAD="0080008000800080"      # four 0x8000 words in a row = failed read fill
mkdir -p "$DIR"

suspicious() { od -An -v -tx1 "$1" | tr -d ' \n' | grep -q "$BAD"; }
valid() { [ -f "$1" ] && [ "$(wc -c < "$1")" = "$CHUNK" ] && ! suspicious "$1"; }

# read_bytes <timing> <start> <len> <outfile>  - two agreeing, non-suspicious reads
read_bytes() {
    rm -f /tmp/ra /tmp/rb
    build/uease $1 $PW --no-run read /tmp/ra -s "$2" -n "$3" >/dev/null 2>&1
    build/uease $1 $PW --no-run read /tmp/rb -s "$2" -n "$3" >/dev/null 2>&1
    [ -f /tmp/ra ] && [ -f /tmp/rb ] || return 1
    [ "$(wc -c < /tmp/ra)" = "$3" ] || return 1
    cmp -s /tmp/ra /tmp/rb || return 1
    suspicious /tmp/ra && return 1
    return 0
}

# read_chunk <off> <outfile> - 1 KB at off, direct then via wider windows
read_chunk() {
    off=$1
    # direct shapes
    for spec in "1024 $off" "3072 $((off - 1024))" "4096 $((off - off % 4096))" \
                "8192 $((off - off % 8192))" "16384 $((off - off % 16384))"; do
        set -- $spec
        len=$1; base=$2
        [ "$base" -lt 0 ] && continue
        [ $((base + len)) -gt "$ROM" ] && continue
        [ "$base" -le "$off" ] && [ $((base + len)) -ge $((off + CHUNK)) ] || continue
        if read_bytes "$P" "$base" "$len"; then
            dd if=/tmp/ra of="$2" bs=1 skip=$((off - base)) count="$CHUNK" 2>/dev/null
            valid "$2" && return 0
        fi
        # same shape with the alternate timing
        if read_bytes "$P2" "$base" "$len"; then
            dd if=/tmp/ra of="$2" bs=1 skip=$((off - base)) count="$CHUNK" 2>/dev/null
            valid "$2" && return 0
        fi
    done
    return 1
}

printf 'chunks: %d x %d bytes\n' "$TOTAL" "$CHUNK"

i=0
while [ "$i" -lt "$TOTAL" ]; do
    off=$((i * CHUNK))
    p=$(printf '%05X' "$off")
    f="$DIR/$p.bin"
    if valid "$f"; then i=$((i + 1)); continue; fi
    printf '[%3d/%d] 0x%s ' "$((i + 1))" "$TOTAL" "$p"
    t=0; ok=0
    while [ "$t" -lt "$TRIES" ]; do
        t=$((t + 1))
        if read_chunk "$off" "$f"; then
            printf '! (%d)\n' "$t"; ok=1; break
        fi
        printf 'X'
        sleep 1
    done
    [ "$ok" -eq 0 ] && printf ' FAIL\n'
    i=$((i + 1))
done

# assemble, keeping offsets aligned with 0xAA placeholders for missing chunks
: > /root/rom.bin
i=0; miss=0
while [ "$i" -lt "$TOTAL" ]; do
    p=$(printf '%05X' $((i * CHUNK)))
    f="$DIR/$p.bin"
    if valid "$f"; then
        cat "$f" >> /root/rom.bin
    else
        dd if=/dev/zero bs="$CHUNK" count=1 2>/dev/null | tr '\000' '\252' >> /root/rom.bin
        echo "0x$p"
        miss=$((miss + 1))
    fi
    i=$((i + 1))
done > /root/rom.miss

printf '=== done, missing %d chunk(s) ===\n' "$miss"
ls -la /root/rom.bin
md5sum /root/rom.bin
if [ -s /root/rom.miss ]; then
    echo "MISSING (0xAA placeholders), re-run to fill:"
    cat /root/rom.miss
else
    echo "complete and verified"
fi
