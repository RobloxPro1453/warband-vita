#!/bin/sh
# Planted-bug check of the host test: nativescr_plant.sh <Modules/Native> [rounds]
# Each line below plants one bug in a copy of source/nativescr.c / nativescr_gen.h (sed on the copy);
# the host test (nativescr_test.c) must fail for every one of them. (Not in the list: a write set not logged
# before a bytecode rerun is seen only if a later stop undoes the whole call; no host world reached that.)
d=$(cd "$(dirname "$0")" && pwd)
src="$d/../../source"
w=${TMPDIR:-/tmp}/nscr_plant
mkdir -p "$w"
rounds=${2:-6}
caught=0
missed=0
while IFS='|' read -r file expr what; do
    [ -z "$file" ] && continue
    cp "$src/nativescr.c" "$src/nativescr_gen.h" "$src/nativescr.h" "$w/"
    sed -i "$expr" "$w/$file"
    if cmp -s "$src/$file" "$w/$file"; then
        echo "plant not applied: $what"
        missed=$((missed + 1))
        continue
    fi
    gcc -O1 -w -fno-fast-math -ffp-contract=off -DNSCR_HOST -include string.h -I"$d" -I"$w" \
        "$d/nativescr_test.c" "$w/nativescr.c" -lm -o "$w/nt" || { echo "build failed: $what"; missed=$((missed + 1)); continue; }
    if (cd "$w" && timeout 600 ./nt "$1" "$rounds" > "$w/out.txt" 2>&1); then
        echo "NOT caught: $what"
        missed=$((missed + 1))
    else
        echo "caught: $what ($(grep -m1 -E 'state word|result ref|differs|MISMATCH|engine errors| s[0-9]+ ref' "$w/out.txt" | cut -c1-110))"
        caught=$((caught + 1))
    fi
done <<'EOF'
nativescr_gen.h|0,/L\[32\] = 7; asg_/s//L[32] = 8; asg_/|partyai: a decision constant 7 -> 8
nativescr_gen.h|/^static int g_eval/,/^}/{0,/MUL64(/s/MUL64(/ADD64(/}|eval: first val_mul as val_add
nativescr_gen.h|/^static int g_assail/,/^}/{0,/ > /s/ > / >= /}|assail: first gt as ge
nativescr_gen.h|/^static int g_pow/,/^}/{0,/GLOB_SET(1002, L\[21\])/s//GLOB_SET(1002, L[22])/}|pow: concession global from the wrong local
nativescr_gen.h|/^static int g_strength/,/^}/{0,/MAX32(L\[6\], 1)/s//MAX32(L[6], 0)/}|strength: val_max 1 -> 0
nativescr_gen.h|/^static int g_follow/,/^}/{0,/REG_SET(0, L\[5\]);/s//REG_SET(0, ADD64(L[5], 1));/}|follow: result reg0 + 1
nativescr_gen.h|/^static int g_defend/,/^}/{0,/n[0-9]*++;/s/++/ += 2/}|defend: first loop step 2
nativescr.c|s/return (int32_t)((uint32_t)h - 1u);/return h;/|val_clamp: hi instead of hi - 1
nativescr.c|s/G_stack(c, k, id, i, 0, v)/G_stack(c, k, id, i, 4, v)/|party_stack_get_size reads the troop id
nativescr.c|s/while (i < n \&\& !(st\[STK_SZ \* i + 8\] \& 1))/while (i < n \&\& !(st[STK_SZ * i + 8] \& 2))/|companion stacks: wrong prisoner bit
nativescr.c|s/^#define UNINIT(c, k) cannot(c, k, W_UNINIT)/#define UNINIT(c, k) ((void)0)/|no check of locals read before set
nativescr.c|/case K_S:/{n;s/if (strcmp/if (0 \&\& strcmp/}|undo does not restore string registers
nativescr.c|/static int G_div/,/^}/s/\*v = a \/ b;/*v = b == 1 ? a : a \/ b + (a % b != 0);/|val_div rounds up
nativescr.c|s/\*v = round_half(r \* 100.0f);/*v = (int32_t)(r * 100.0f);/|store_relation truncates
nativescr.c|/static void x_pre/,/^}/s/log_sreg(k, (int)i);/;/|string register writes of engine ops not logged
nativescr.c|/static int pcsb_loop/,/^}/s/L14 = L11 \/ 8;/L14 = L11 \/ 4;/|pcsb: table path, distance band 15-20 as /4
nativescr.c|/static int n_initai/,/^}/s/    pcsb_built = 0;/    pcsb_build(c->g);/|pcsb: table built before the strength loops (stale slot 56)
nativescr.c|/static void pcsb_build/,/^}/s/e->l11 = pslot(pp, 56);/e->l11 = pslot(pp, 56) + (i == 200);/|pcsb: one stale table entry
nativescr_gen.h|/^static int g_fcatk/,/^}/{0,/ > /s/ > / >= /}|fcatk: keep the max with ge
EOF
echo "planted bugs: $caught caught, $missed not caught"
[ "$missed" -eq 0 ]
