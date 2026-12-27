#!/bin/sh
# Wii U patches to locally generated NO100F (GIHE78) translation shards.
#
# The Wii U has no asynchronous interrupt source. A few guest loops spin on a
# memory word that only an interrupt-time callback changes, with no call inside
# the loop where the runtime could deliver that interrupt (and at -O1 the load
# may be hoisted out of the loop). Each patch inserts, under __WIIU__ only, a
# call to WiiUGuestSpinWait (wiiu/runtime/native_deferred_services.cpp) at the
# top of such a loop. The call syncs r1 first, so the callbacks it runs use stack
# below the current frame.
#
# Idempotent: a shard that already carries the marker is left alone. Re-run
# after regenerating the shards (the Makefile's native-game-product does).
#
# Patched loops (AX user frame counter at r13-29276, advanced by the AX frame
# callback 0x800D9EF8):
#   0x800D86AC in fn_800D85EC  (wait for voices to stop, before a level load)
#   0x800D8784 in fn_800D875C  (sound fade-out after "New Game")
set -e
ROOT="${1:?usage: patch_no100f_shards.sh <build_shards dir>}"
MARK="WIIU_NO100F_SPIN_PATCH"
patch_loop() {
    label="$1"
    file=$(grep -l "^${label}:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ]; then
        echo "patch_no100f_shards: ${label} not found (shards regenerated differently?)" >&2
        return 1
    fi
    if grep -q "${MARK} ${label}" "$file"; then
        return 0
    fi
    # The line after "label:" is "{"; insert the service call right after it.
    sed -i "/^${label}:\$/{n;a\\
#if defined(__WIIU__) /* ${MARK} ${label} */\\
    ctx->gpr[1] = r1; WiiUGuestSpinWait(ctx);\\
#endif
}" "$file"
    if ! grep -q "extern \"C\" void WiiUGuestSpinWait" "$file"; then
        sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
#if defined(__WIIU__)\
extern "C" void WiiUGuestSpinWait(CpuContext* ctx);\
#endif/' "$file"
    fi
    echo "patch_no100f_shards: patched ${label} in $(basename "$file")"
}
patch_loop loc_800D86AC
patch_loop loc_800D8784

# Test switch: fn_800DA8F8 plays one Bink movie (logos, attract movie, cutscenes).
# With skip_movies.flag on the SD card (WiiUSkipMovies) it returns before
# touching anything, after setting the "movie finished" flag (r13-29240 < 0)
# that its caller fn_800DB444 loops on.
patch_movie_skip() {
    label=loc_800DA8F8
    file=$(grep -l "^${label}:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ]; then
        echo "patch_no100f_shards: ${label} not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_MOVIE_SKIP" "$file" && return 0
    sed -i "/^${label}:\$/{n;a\\
#if defined(__WIIU__) /* WIIU_NO100F_MOVIE_SKIP */\\
    if (WiiUSkipMovies()) { MemoryInline::FlatWrite32((r13 + -29240), 0xFFFFFFFFu); return; }\\
#endif
}" "$file"
    sed -i '0,/^extern "C" void WiiUGuestSpinWait(CpuContext\* ctx);$/s//extern "C" void WiiUGuestSpinWait(CpuContext* ctx);\
extern "C" bool WiiUSkipMovies();/' "$file"
    echo "patch_no100f_shards: patched ${label} (movie skip) in $(basename "$file")"
}
patch_movie_skip

# GX thread: fn_800FDDD0 is GXSetDrawSync. The engine reads the token back right away (XFB swap,
# memory card screen) and expects it reached, as it was when GX ran on the game thread; record it
# on the game thread before the BP writes go into the FIFO (WiiUNoteDrawSyncToken, gx_fifo.cpp).
patch_drawsync() {
    label=loc_800FDDD0
    file=$(grep -l "^${label}:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ]; then
        echo "patch_no100f_shards: ${label} not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_DRAWSYNC" "$file" && return 0
    sed -i "/^${label}:\$/{n;a\\
#if defined(__WIIU__) /* WIIU_NO100F_DRAWSYNC */\\
    WiiUNoteDrawSyncToken(r3);\\
#endif
}" "$file"
    sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
#if defined(__WIIU__)\
extern "C" void WiiUNoteDrawSyncToken(uint32_t token);\
#endif/' "$file"
    echo "patch_no100f_shards: patched ${label} (draw sync token) in $(basename "$file")"
}
patch_drawsync

# fn_80176B30 (XFB submit) tests "all three XFBs in use" with interrupts off, restores them and
# then calls OSSleepThread(retrace queue). The runtime delivers a pending VI retrace exactly at
# OSRestoreInterrupts, so the post-retrace callback can free a buffer and wake the queue before
# the thread sleeps; with every buffer then shown nothing wakes it again (memory card screen hang).
# Re-test the ring right before sleeping (WiiUNo100fXfbRingFull, gx_fifo.cpp).
patch_xfb_sleep() {
    file=$(grep -l "^loc_80176B98:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ]; then
        echo "patch_no100f_shards: loc_80176B98 not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_XFB_SLEEP" "$file" && return 0
    end=$(grep -n "^loc_80176B98:\$" "$file" | cut -d: -f1)
    line=$(head -n "$end" "$file" | grep -n "InvokeDirectCpu<0x80108708u>(ctx);" | tail -n 1 | cut -d: -f1)
    if [ -z "$line" ] || [ $((end - line)) -gt 40 ]; then
        echo "patch_no100f_shards: OSSleepThread call before loc_80176B98 not found" >&2
        return 1
    fi
    sed -i "${line}s|InvokeDirectCpu<0x80108708u>(ctx);|if (WiiUNo100fXfbRingFull()) InvokeDirectCpu<0x80108708u>(ctx); /* WIIU_NO100F_XFB_SLEEP */|" "$file"
    sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
extern "C" bool WiiUNo100fXfbRingFull();/' "$file"
    echo "patch_no100f_shards: patched XFB submit sleep in $(basename "$file")"
}
patch_xfb_sleep

# NO100F post-retrace callback (fn_80175BB0): swap if the frame copy is done (dd, -27560) and its
# token has passed (vb, -27556), then always clear vb. On hardware the copy is done before the
# token passes, so vb never meets dd == 0; here the breakpoint callback that sets dd can come after
# the token, and a vb cleared then is never set again (pending -27564 was used up): the XFB submit
# sleeps forever (black screen at boot, 2026-12-21). Clear vb only when the swap happened.
patch_xfb_vblank() {
    file=$(grep -l "^loc_80175BE0:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ]; then
        echo "patch_no100f_shards: loc_80175BE0 not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_XFB_VBLANK" "$file" && return 0
    be0=$(grep -n "^loc_80175BE0:\$" "$file" | cut -d: -f1)
    clr=$(tail -n +"$be0" "$file" | grep -n "MemoryInline::FlatWrite32((r13 + -27556), r0);" | head -n 1 | cut -d: -f1)
    dd=$(head -n "$be0" "$file" | grep -n "MemoryInline::FlatWrite32((r13 + -27560), r0);" | tail -n 1 | cut -d: -f1)
    if [ -z "$clr" ] || [ "$clr" -gt 6 ] || [ -z "$dd" ] || [ $((be0 - dd)) -gt 6 ]; then
        echo "patch_no100f_shards: post-retrace vb clear not found" >&2
        return 1
    fi
    clr=$((be0 + clr - 1))
    sed -i "${clr}s|MemoryInline::FlatWrite32((r13 + -27556), r0);|/* WIIU_NO100F_XFB_VBLANK: vb kept until the swap */|" "$file"
    sed -i "${dd}s|MemoryInline::FlatWrite32((r13 + -27560), r0);|MemoryInline::FlatWrite32((r13 + -27560), r0); MemoryInline::FlatWrite32((r13 + -27556), r0);|" "$file"
    echo "patch_no100f_shards: patched post-retrace vb clear in $(basename "$file")"
}
patch_xfb_vblank

# fn_80144E8C: skinned-vertex blend (paired-single asm). Run natively (WiiUSkinBlend,
# wiiu/runtime/skin_blend_wiiu.cpp); it returns false to fall back to the translated body.
# WiiUSkinBlendAfter at the exit is for skin_check.flag (compares both results).
patch_skin_blend() {
    file=$(grep -l "^loc_80144E8C:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ]; then
        echo "patch_no100f_shards: loc_80144E8C not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_SKIN_BLEND" "$file" && return 0
    if ! grep -q "^loc_8014516C:\$" "$file"; then
        echo "patch_no100f_shards: loc_8014516C (skin blend exit) not found" >&2
        return 1
    fi
    sed -i "/^loc_80144E8C:\$/{n;a\\
#if defined(__WIIU__) /* WIIU_NO100F_SKIN_BLEND */\\
    if (WiiUSkinBlend(r1, r3, r4, r5, r6, r7, r8, r9, r10, ctx->gqr[6], ctx->gqr[7])) return;\\
#endif
}" "$file"
    sed -i "/^loc_8014516C:\$/{n;a\\
#if defined(__WIIU__) /* WIIU_NO100F_SKIN_BLEND exit */\\
    WiiUSkinBlendAfter();\\
#endif
}" "$file"
    sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
#if defined(__WIIU__)\
extern "C" bool WiiUSkinBlend(uint32_t r1, uint32_t r3, uint32_t r4, uint32_t r5, uint32_t r6, uint32_t r7, uint32_t r8, uint32_t r9, uint32_t r10, uint32_t gqr6, uint32_t gqr7);\
extern "C" void WiiUSkinBlendAfter();\
#endif/' "$file"
    echo "patch_no100f_shards: patched skin blend in $(basename "$file")"
}
patch_skin_blend

# Stream voices (music), DVD chunk callback fn_800DA71C: the refill callback ends a track when bytes
# read (+0x90) equals the value saved at the last ARAM crossing (+0x94), but a new stream resets only
# +0x90. A stream stopped after one crossing leaves 0xBB80 in +0x94, and the next stream in that slot
# then looks finished at its first crossing and repeats ~1 s of its start forever. Clear +0x94 on a
# stream's first chunk (bytes read still 0), as FrightWorks does (no100f_stream_read, issue 14).
patch_stream_prev_read() {
    file=$(grep -l "^loc_800DA738:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ]; then
        echo "patch_no100f_shards: loc_800DA738 not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_STREAM_PREV" "$file" && return 0
    sed -i "/^loc_800DA738:\$/{n;a\\
    if (MemoryInline::FlatRead32((r4 + 144)) == 0u) MemoryInline::FlatWrite32((r4 + 148), 0u); /* WIIU_NO100F_STREAM_PREV */
}" "$file"
    echo "patch_no100f_shards: patched stream end-of-track reset in $(basename "$file")"
}
patch_stream_prev_read

# AX voice address setters (AXSetVoiceLoop/LoopAddr/EndAddr/CurrentAddr): each sets its own sync bit
# in the voice's flags (+0x1C). When a complete address reset (0x1000) is still pending, the SDK's
# sync applies the partial bits first and the reset is lost (movie restarts). Keep the full commit
# instead: clear the partial bits so it copies the latest shadow, this edit included (FrightWorks
# ax_address_sync, 5ae0e1d).
patch_ax_sync() {
    addr="$1"; bit="$2"
    file=$(grep -l "void func_${addr}(" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ]; then
        echo "patch_no100f_shards: func_${addr} not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_AX_SYNC ${addr}" "$file" && return 0
    start=$(grep -n "void func_${addr}(" "$file" | cut -d: -f1)
    end=$(tail -n +"$start" "$file" | grep -n "RECOMP_GUEST_ABI" | head -n 1 | cut -d: -f1)
    end=$((start + end - 1))
    count=$(sed -n "${start},${end}p" "$file" | grep -c "r0 = (r0 | ${bit});")
    if [ "$count" != "1" ]; then
        echo "patch_no100f_shards: sync bit ${bit} in func_${addr} found ${count} times" >&2
        return 1
    fi
    sed -i "${start},${end}s/r0 = (r0 | ${bit});/r0 = (r0 \& 4096u) ? (r0 \& ~0x1E000u) : (r0 | ${bit}); \/* WIIU_NO100F_AX_SYNC ${addr} *\//" "$file"
    echo "patch_no100f_shards: patched AX sync in func_${addr} ($(basename "$file"))"
}
patch_ax_sync 800F887C 8192
patch_ax_sync 800F88C8 16384
patch_ax_sync 800F891C 32768
patch_ax_sync 800F8970 65536

# fn_80189758 (RwIm3D render node): write a draw's vertices into the GX queue in one native loop
# (WiiUIm3dVertices, wiiu/runtime/gx_copy_wiiu.cpp). r0 = primitive type at both labels, right after
# GXBegin; loc_8018A0FC is the epilogue, which restores every register it returns.
patch_im3d_vertices() {
    file=$(grep -l "^loc_801897C0:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ] || ! grep -q "^loc_80189CB8:\$" "$file" || ! grep -q "^loc_8018A0FC:\$" "$file"; then
        echo "patch_no100f_shards: im3d labels not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_IM3D" "$file" && return 0
    sed -i "/^loc_801897C0:\$/{n;a\\
#if defined(__WIIU__) /* WIIU_NO100F_IM3D indexed */\\
    if (WiiUIm3dVertices(r31, r29, MemoryInline::FlatRead32((r30 + 44)), r0, MemoryInline::FlatRead32(r30) \& 1u)) goto loc_8018A0FC;\\
#endif
}" "$file"
    sed -i "/^loc_80189CB8:\$/{n;a\\
#if defined(__WIIU__) /* WIIU_NO100F_IM3D */\\
    if (WiiUIm3dVertices(r31, 0u, MemoryInline::FlatRead16(MemoryInline::FlatRead32((r13 + -27416))), r0, MemoryInline::FlatRead32(r30) \& 1u)) goto loc_8018A0FC;\\
#endif
}" "$file"
    sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
#if defined(__WIIU__)\
extern "C" bool WiiUIm3dVertices(uint32_t vertices, uint32_t indices, uint32_t count, uint32_t type, uint32_t textured);\
#endif/' "$file"
    echo "patch_no100f_shards: patched im3d vertices in $(basename "$file")"
}
patch_im3d_vertices

# fn_80016958: debug fill of the largest free heap block, every frame in the menus
# (WiiUFillFreeBlock, wiiu/runtime/gx_copy_wiiu.cpp).
patch_heap_fill() {
    file=$(grep -l "^loc_800169BC:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    if [ -z "$file" ] || ! grep -q "^loc_800169E8:\$" "$file"; then
        echo "patch_no100f_shards: heap fill labels not found (shards regenerated differently?)" >&2
        return 1
    fi
    grep -q "WIIU_NO100F_HEAP_FILL" "$file" && return 0
    sed -i "/^loc_800169BC:\$/{n;a\\
#if defined(__WIIU__) /* WIIU_NO100F_HEAP_FILL */\\
    if (WiiUFillFreeBlock(r3, r31)) goto loc_800169E8;\\
#endif
}" "$file"
    sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
#if defined(__WIIU__)\
extern "C" bool WiiUFillFreeBlock(uint32_t block, uint32_t size);\
#endif/' "$file"
    echo "patch_no100f_shards: patched heap fill in $(basename "$file")"
}
patch_heap_fill

# Prologue spills of scalar FPRs (~940): two stores instead of packing a pair through the stack
# (PPC_PsqStScalarStackInline, runtime/include/isa/ppc_isa_quantized.h).
patch_psq_spills() {
    files=$(grep -lE 'PPC_PsqStStackInline<0u, 0u>\(ctx, [A-Za-z0-9_]+, PPC_PsFromScalarInline\(f[0-9]+\.d\)\);' "$ROOT"/base_common/*.cpp 2>/dev/null || true)
    [ -z "$files" ] && return 0
    sed -i -E 's/PPC_PsqStStackInline<0u, 0u>\(ctx, ([A-Za-z0-9_]+), PPC_PsFromScalarInline\((f[0-9]+\.d)\)\);/PPC_PsqStScalarStackInline(ctx, \1, \2);/' $files
    echo "patch_no100f_shards: patched psq spills in $(echo "$files" | wc -l) shards"
}
patch_psq_spills

# r1 (stack) and r13/r2 (small data) relative accesses are always plain MEM1: send them past the
# page tables (FlatReadRam*/FlatWriteRam*, FlatReadSda*/FlatWriteSda*, runtime/include/memory_access.h).
patch_ram_access() {
    t='(8|16|32|Float32|Float64)'
    files=$(grep -lE "Flat(Read|Write)$t\(\((r1|r2|r13) \+ |(Read|Write)Resolved$t\(guest_range_[0-9]+, [0-9]+u, \((r1|r2|r13) \+ " "$ROOT"/base_common/*.cpp 2>/dev/null || true)
    [ -z "$files" ] && return 0
    sed -i -E \
        -e "s/\bFlat(Read|Write)$t\(\((r1|r2) \+ /Flat\1Ram\2((\3 + /g" \
        -e "s/\bFlat(Read|Write)$t\(\(r13 \+ /Flat\1Sda\2((r13 + /g" \
        -e "s/\b(Read|Write)Resolved$t\(guest_range_[0-9]+, [0-9]+u, \((r1|r2) \+ /Flat\1Ram\2((\3 + /g" \
        -e "s/\b(Read|Write)Resolved$t\(guest_range_[0-9]+, [0-9]+u, \(r13 \+ /Flat\1Sda\2((r13 + /g" $files
    echo "patch_no100f_shards: patched RAM accesses in $(echo "$files" | wc -l) shards"
}
patch_ram_access

# OSGetSoundMode: start from the Wii U sound setting (WiiUSoundModeFromConsole).
patch_stereo() {
    file=$(grep -l '^loc_801077E8:$' "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    [ -z "$file" ] && { echo "patch_no100f_shards: loc_801077E8 not found" >&2; return 1; }
    grep -q WIIU_NO100F_STEREO "$file" && return 0
    sed -i '/^loc_801077E8:$/{n;a\
#if defined(__WIIU__) /* WIIU_NO100F_STEREO */\
    WiiUSoundModeFromConsole();\
#endif
}' "$file"
    sed -i 's/^extern "C" void func_801077E8(CpuContext\* MKW_RESTRICT ctx)$/extern "C" void WiiUSoundModeFromConsole();\
&/' "$file"
    echo "patch_no100f_shards: patched stereo default in $(basename "$file")"
}
patch_stereo

# fn_8000F5E8: the pad's button word, just before it is stored: Wii U button layout while playing
# (WiiUGameButtons, wiiu/source/controller_input.cpp). 0x80270E18 (r13-29800) = game mode, 0x80245CF4 = scene.
patch_buttons() {
    file=$(grep -l '^loc_8000F7B8:$' "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    [ -z "$file" ] && { echo "patch_no100f_shards: loc_8000F7B8 not found" >&2; return 1; }
    grep -q WIIU_NO100F_BUTTONS "$file" && return 0
    start=$(grep -n '^loc_8000F7B8:$' "$file" | cut -d: -f1)
    line=$(tail -n +"$start" "$file" | grep -n 'MemoryInline::FlatWrite32(r31, r4);' | head -n 1 | cut -d: -f1)
    if [ -z "$line" ] || [ "$line" -gt 45 ]; then
        echo "patch_no100f_shards: button word store not found" >&2
        return 1
    fi
    line=$((start + line - 1))
    sed -i "${line}i\\
#if defined(__WIIU__) /* WIIU_NO100F_BUTTONS */\\
    { const uint32_t scene = MemoryInline::FlatRead32(0x80245CF4u);\\
      r4 = WiiUGameButtons(MemoryInline::FlatRead16((r30 + 84)), r4, MemoryInline::FlatRead32(0x80270E18u),\\
                           (scene >= 0x80000000u \&\& scene < 0x81800000u) ? MemoryInline::FlatRead32((scene + 108)) : 0u); }\\
#endif" "$file"
    sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
#if defined(__WIIU__)\
extern "C" uint32_t WiiUGameButtons(uint32_t port, uint32_t word, uint32_t mode, uint32_t scene);\
#endif/' "$file"
    echo "patch_no100f_shards: patched button word in $(basename "$file")"
}
patch_buttons

# fn_800D3EA0 / fn_800D4B08: a text box collects this frame's button presses in +244. Let the game's X count
# as A there with the Wii U layout (WiiUTextBoxPress, wiiu/source/controller_input.cpp).
patch_textbox() {
    file=$(grep -l '^loc_800D3EBC:$' "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    [ -z "$file" ] && { echo "patch_no100f_shards: loc_800D3EBC not found" >&2; return 1; }
    grep -q WIIU_NO100F_TEXTBOX "$file" && return 0
    for label in 800D3EBC:800D4058 800D4B24:800D4CC0; do
        for want in "${label%:*}" "${label#*:}"; do
            [ "$(grep -c "^loc_$want:\$" "$file")" = 1 ] || { echo "patch_no100f_shards: loc_$want not found" >&2; return 1; }
        done
        sed -i -e "/^loc_${label%:*}:\$/,/^}/s/^    r6 = MemoryInline::FlatRead32((r5 + 48));\$/&\n#if defined(__WIIU__) \/* WIIU_NO100F_TEXTBOX *\/\n    wiiu_page = WiiUTextBoxPress(r3, MemoryInline::FlatRead32((r3 + 240)), r6);\n#endif/" \
            -e "/^loc_${label#*:}:\$/,/^}/s/^{\$/{\n#if defined(__WIIU__) \/* WIIU_NO100F_TEXTBOX *\/\n    if (wiiu_page) MemoryInline::FlatWrite32((r3 + 244), MemoryInline::FlatRead32((r3 + 244)) | wiiu_page);\n#endif/" "$file"
    done
    for fn in 800D3EA0 800D4B08; do
        sed -i "/^extern \"C\" void func_$fn(CpuContext\* MKW_RESTRICT ctx)\$/,/^{/s/^{\$/{\n    uint32_t wiiu_page = 0; (void)wiiu_page;/" "$file"
    done
    sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
#if defined(__WIIU__)\
extern "C" uint32_t WiiUTextBoxPress(uint32_t box, uint32_t flags, uint32_t pressed);\
#endif/' "$file"
    if [ "$(grep -c 'wiiu_page' "$file")" != 6 ]; then
        echo "patch_no100f_shards: text box patch incomplete" >&2
        return 1
    fi
    echo "patch_no100f_shards: patched text boxes in $(basename "$file")"
}
patch_textbox

# fn_8003CE50: the sound listener. The game stores up x at as "right", which points to the screen's left, so every
# positioned sound plays on the wrong side. Negate the stored vector (0x80239018); only the pan reads it.
# (Bug found by FrightWorks, no100f_sound_pan.cpp.)
patch_sound_pan() {
    file=$(grep -l '^loc_8003CED4:$' "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    [ -z "$file" ] && { echo "patch_no100f_shards: loc_8003CED4 not found" >&2; return 1; }
    grep -q WIIU_NO100F_PAN "$file" && return 0
    sed -i '/^loc_8003CED4:$/,/^}/s/^{$/{\
#if defined(__WIIU__) \/* WIIU_NO100F_PAN *\/\
    for (uint32_t at = 0x80239018u; at < 0x80239024u; at += 4u) MemoryInline::FlatWrite32(at, MemoryInline::FlatRead32(at) ^ 0x80000000u);\
#endif/' "$file"
    grep -q WIIU_NO100F_PAN "$file" || { echo "patch_no100f_shards: sound pan patch failed" >&2; return 1; }
    echo "patch_no100f_shards: patched sound sides in $(basename "$file")"
}
patch_sound_pan

# Live story cutscenes (wiiu/runtime/cutscene_wiiu.cpp): these functions get the name func_X_game, and that file's
# func_X, which calls them, takes their place for every caller.
patch_live_scenes() {
    for fn in 80046054 80045F08 800ABBA4 8001E9DC 8006CA9C 80014A20 800CFD14 800CEF98 80104724 80104820 8015986C 80005274 8000518C 80016644 80016674 800D2D28 800458D4 80160BF4 8003FE9C 8003FD6C 8003FF84 80108B70 8001639C 80016504 800D3B48; do
        grep -q "^extern \"C\" void func_${fn}_game(CpuContext" "$ROOT"/base_common/*.cpp && continue
        file=$(grep -l "^extern \"C\" void func_$fn(CpuContext\* MKW_RESTRICT ctx)" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
        [ -z "$file" ] && { echo "patch_no100f_shards: func_$fn not found" >&2; return 1; }
        sed -i "s/^extern \"C\" void func_$fn(CpuContext\* MKW_RESTRICT ctx)/extern \"C\" void func_${fn}_game(CpuContext* MKW_RESTRICT ctx)/" "$file"
        echo "patch_no100f_shards: func_$fn hooked for live scenes in $(basename "$file")"
    done
}
patch_live_scenes

# Face shapes in fn_8000EC6C: blended natively (WiiUMorphBlend, skin_blend_wiiu.cpp).
patch_morph_blend() {
    file=$(grep -l "^loc_8000EFC0:\$" "$ROOT"/base_common/*.cpp 2>/dev/null | head -n 1)
    [ -z "$file" ] && { echo "patch_no100f_shards: loc_8000EFC0 not found" >&2; return 1; }
    grep -q "WIIU_NO100F_MORPH_BLEND" "$file" && return 0
    sed -i "/^loc_8000EFC0:\$/{n;a\\
    if (WiiUMorphBlend(r1, r31, MemoryInline::FlatReadSda32((r13 + -31436)), MemoryInline::FlatReadSda32((r13 + -31444)), f31.d)) goto loc_8000F220; /* WIIU_NO100F_MORPH_BLEND */
}" "$file"
    sed -i '0,/^#include "abi_bridge.h"$/s//#include "abi_bridge.h"\
extern "C" bool WiiUMorphBlend(uint32_t r1, uint32_t shapes, uint32_t vertices, uint32_t to, double scale);/' "$file"
    echo "patch_no100f_shards: patched face shapes in $(basename "$file")"
}
patch_morph_blend
