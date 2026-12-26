#!/bin/bash
# Crash-safe M2 re-arm for nullarc on Phoenix / Hawk Point (Radeon 780M).
#
# The kernel PhxAMDFB::takeBootArming() is single-shot: it consumes and deletes
# `nvram phxfb-boot` at boot start, so an early panic/blackscreen automatically
# falls back to the M1 IONDRVFramebuffer on the next boot. This daemon re-arms
# `nvram phxfb-boot=1` ONLY after the running boot is already healthy on M2:
#   PhxAMDFB + NMXAccel + v2 gate + a stable WindowServer + zero faults
#   (+ zero-copy 1/1/1 while it is enabled) for a full stabilization window.
# It re-arms only while the opt-in /Users/Shared/gpu/phxboot-m2 exists and the
# kill switch /Users/Shared/gpu/phxboot-off is absent.
# It never modifies EFI, kexts or SIP; the only side effects are the two NVRAM
# writes (phxfb-boot=1 and IONVRAM-FORCESYNCNOW-PROPERTY=phxfb) and sync.
# PHX_REARM_DRY_RUN=1 logs the writes without making them; PHX_REARM_* override
# the paths (tests).
set -u

M2_FLAG="${PHX_REARM_M2_FLAG:-/Users/Shared/gpu/phxboot-m2}"
CONF="${PHX_REARM_CONF:-/Library/Preferences/local.nullarc.conf}"
GLOBAL_OFF="${PHX_REARM_GLOBAL_OFF:-/Users/Shared/gpu/phx-off}"
BOOT_OFF="${PHX_REARM_BOOT_OFF:-/Users/Shared/gpu/phxboot-off}"
ZC_OFF="${PHX_REARM_ZC_OFF:-/Users/Shared/gpu/phxzc-off}"
M2_RETRY_MARK="${PHX_REARM_M2_RETRY_MARK:-/Users/Shared/gpu/phxboot-m2.retry}"
PHXBOOT_MARK="${PHX_REARM_PHXBOOT_MARK:-/var/db/phxboot.pending}"
ZC_MARK="${PHX_REARM_ZC_MARK:-/var/db/phxzc.pending}"
LOG="${PHX_REARM_LOG:-/var/log/phx-m2-rearm.log}"
DR="${PHX_REARM_DR:-/Library/Logs/DiagnosticReports}"
WAIT_MAX_S="${PHX_REARM_WAIT_MAX:-180}"
STABLE_S="${PHX_REARM_STABLE_S:-15}"
DRY_RUN="${PHX_REARM_DRY_RUN:-0}"
V2_GATE="${PHX_REARM_V2_GATE:-/Users/Shared/phx-v2/startup/pm-gate.conf}"
V2_PYTHON="${PHX_REARM_V2_PYTHON:-/usr/bin/python3}"
SYSCTL_BIN="${PHX_REARM_SYSCTL_BIN:-/usr/sbin/sysctl}"
IOREG_BIN="${PHX_REARM_IOREG_BIN:-/usr/sbin/ioreg}"
PGREP_BIN="${PHX_REARM_PGREP_BIN:-/usr/bin/pgrep}"
NVRAM_BIN="${PHX_REARM_NVRAM_BIN:-/usr/sbin/nvram}"
OSASCRIPT_BIN="${PHX_REARM_OSASCRIPT_BIN:-/usr/bin/osascript}"

V2_TOOL=""
V2_CONFIG=""
# legacy: no gate path at all; v2: a valid gate file; refuse: a gate path exists but is unusable
V2_MODE="legacy"

log() {
    local ts
    ts="$(date '+%F %T')"
    printf '%s [phx-m2-rearm] %s\n' "$ts" "$*" >>"$LOG" 2>/dev/null || true
    printf '%s [phx-m2-rearm] %s\n' "$ts" "$*"
}

is_int() {
    case "$1" in
        ''|'-') return 1 ;;
        -* ) case "${1#-}" in *[!0-9]*) return 1 ;; esac ;;
        *  ) case "$1" in *[!0-9]*) return 1 ;; esac ;;
    esac
    return 0
}

sget() {
    "$SYSCTL_BIN" -n "$1" 2>/dev/null || echo ""
}

online_displays() {
    # Echo the current main ID so a different online panel cannot mask a lost display.
    local out
    out="$("$V2_PYTHON" -B -c '
import subprocess, sys
try:
    sys.exit(subprocess.run(sys.argv[1:], timeout=2).returncode)
except (OSError, subprocess.TimeoutExpired):
    sys.exit(1)
' "$OSASCRIPT_BIN" -l JavaScript -e 'ObjC.import("CoreGraphics");
var main = $.CGMainDisplayID();
var count = Ref();
var rc = $.CGGetOnlineDisplayList(0, null, count);
var ready = rc === 0 && count[0] > 0 && main !== 0 &&
    $.CGDisplayIsOnline(main) == 1 && $.CGDisplayIsActive(main) == 1 &&
    $.CGDisplayIsBuiltin(main) == 1 && $.CGDisplayIsAsleep(main) == 0 &&
    $.CGDisplayPixelsWide(main) > 0 && $.CGDisplayPixelsHigh(main) > 0;
rc !== 0 ? -1 : (ready ? main : 0);' 2>/dev/null)" || return 1
    is_int "$out" && [ "$out" -gt 0 ] || return 1
    echo "$out"
}

count_ws_reports() {
    local n=0 f
    [ -d "$DR" ] && [ -r "$DR" ] || return 1
    for f in "$DR"/WindowServer[-_]*.ips "$DR"/WindowServer[-_]*.spin; do
        [ -f "$f" ] || continue
        n=$((n + 1))
    done
    echo "$n"
}

# A gate path is present when anything occupies it, including a dangling symlink (`-e` is false there) or a
# non-regular file. Only a definitely absent path may use the legacy behaviour.
v2_gate_present() {
    [ -e "$V2_GATE" ] || [ -L "$V2_GATE" ]
}

# The v2 package installs this root-owned KEY=value file (never sourced) naming the startup tool and the
# config. A missing file keeps the legacy behaviour; a file that names anything but two absolute,
# existing, whitespace-free paths is refused, never half-applied and never silently downgraded.
load_v2_gate() {
    [ -f "$V2_GATE" ] && [ -r "$V2_GATE" ] && [ -x "$V2_PYTHON" ] || return 1
    local line key val tool="" config=""
    while IFS= read -r line || [ -n "$line" ]; do
        line="${line%%#*}"
        line="$(printf '%s' "$line" | tr -d ' \t\r')"
        [ -n "$line" ] || continue
        key="${line%%=*}"
        val="${line#*=}"
        [ "$key" != "$line" ] || return 1
        case "$key" in
            PHX_V2_GATE_TOOL)   tool="$val" ;;
            PHX_V2_GATE_CONFIG) config="$val" ;;
            *) return 1 ;;
        esac
    done <"$V2_GATE" || return 1
    [ -n "$tool" ] && [ -n "$config" ] || return 1
    case "$tool$config" in *[!A-Za-z0-9._/-]*) return 1 ;; esac
    case "$tool" in /*) ;; *) return 1 ;; esac
    case "$config" in /*) ;; *) return 1 ;; esac
    [ -x "$tool" ] && [ -f "$config" ] || return 1
    V2_TOOL="$tool"
    V2_CONFIG="$config"
    V2_MODE="v2"
    return 0
}

# A --boot-state result is transient (retry-worthy) ONLY for a genuinely in-progress
# startup: rc 2 with state "running"/reason "startup-running", or rc 2 with
# state "pending"/reason "no-record" (the once-per-boot journal is not written yet).
# Everything else (failed, unknown, journal-unknown, other-boot, boot-unknown,
# invalid JSON, non-2 exit codes) is terminal and must fail closed without retrying.
v2_boot_state_transient() {
    local rc="$1" out="$2"
    [ "$rc" -eq 2 ] || return 1
    case "$out" in
        *'"reason": "startup-running"'*'"state": "running"'*) return 0 ;;
        *'"state": "running"'*'"reason": "startup-running"'*) return 0 ;;
        *'"reason": "no-record"'*'"state": "pending"'*) return 0 ;;
        *'"state": "pending"'*'"reason": "no-record"'*) return 0 ;;
    esac
    return 1
}

# This boot's startup must be ready (`--boot-state` 0) AND `--pm-ready` must pass (0). Refuse anything else.
# A transient in-progress startup (journal still running, or not yet written) is
# retried every 2s, sharing the remaining WAIT_MAX_S budget via `waited`, re-checking
# BOOT_OFF/M2_FLAG each round. Terminal failures never retry.
v2_gate() {
    if [ "$V2_MODE" = "refuse" ] || { [ "$V2_MODE" = "v2" ] && ! v2_gate_present; }; then
        log "v2 gate: unusable gate path $V2_GATE; skipping M2 re-arm"
        return 1
    fi
    if [ "$V2_MODE" != "v2" ]; then
        log "v2 gate: no v2 startup gate configured; proceeding"
        return 0
    fi
    local rc out evidence waiting=0
    while :; do
        if [ -e "$BOOT_OFF" ] || [ -e "$GLOBAL_OFF" ]; then
            log "phxboot-off appeared during v2 gate wait: skipping M2 re-arm"
            return 1
        fi
        if [ ! -e "$M2_FLAG" ]; then
            log "opt-in $M2_FLAG disappeared during v2 gate wait: leaving single-shot M2 semantics"
            return 1
        fi
        out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --boot-state 2>&1)"; rc=$?
        if [ "$rc" -eq 0 ]; then
            break
        fi
        if ! v2_boot_state_transient "$rc" "$out"; then
            log "v2 gate: this boot's startup is not ready (boot-state rc=$rc): $out; skipping M2 re-arm"
            return 1
        fi
        if [ "$waited" -ge "$WAIT_MAX_S" ]; then
            log "v2 gate: boot startup still in progress (rc=$rc) after ${waited}s; WAIT_MAX_S=${WAIT_MAX_S}s exceeded; skipping M2 re-arm: $out"
            return 1
        fi
        if [ "$waiting" -eq 0 ]; then
            log "v2 gate: boot startup still in progress (rc=$rc); waiting up to ${WAIT_MAX_S}s (already waited ${waited}s)"
            waiting=1
        fi
        sleep 2
        waited=$((waited + 2))
    done
    # Match this session to the runner that released the hold. A respawned
    # WindowServer can be stable for 15 seconds yet belong to a failed boot.
    if ! evidence="$("$V2_PYTHON" -B -c '
import json, sys
state = json.load(sys.stdin)
ws = state.get("window_server_metal") or {}
if (state.get("state") != "ready" or state.get("desktop") != "m2" or state.get("outcome") != "started"
        or ws.get("ready") is not True or ws.get("metal") is not True or ws.get("headless") != 0
        or ws["head0_after"] <= ws["head0_before"] or type(ws.get("failed")) is not int
        or (ws.get("scaled") == 1 and (ws.get("latched") != 1 or not ws.get("handed")))):
    sys.exit(1)
print(ws["pid"], ws["main"], ws["reports"], ws["failed"])
' <<<"$out")"; then
        log "v2 gate: missing current M2 Metal handoff"
        return 1
    fi
    read -r ws_before main_before reports_before failed_before <<<"$evidence"
    log "v2 gate: M2 ready for WindowServer $ws_before"
    out="$("$V2_PYTHON" -B "$V2_TOOL" --config "$V2_CONFIG" --pm-ready 2>&1)"; rc=$?
    if [ "$rc" -ne 0 ]; then
        log "v2 gate: --pm-ready rc=$rc: $out; skipping M2 re-arm"
        return 1
    fi
    log "v2 gate: pm-ready: $out"
    return 0
}

# Ensure the log is readable without root.
touch "$LOG" 2>/dev/null && chmod 0644 "$LOG" 2>/dev/null || true

log "start (pid=$$ dry_run=$DRY_RUN gate=$V2_GATE)"

# ---- safe early exits: never write phxfb-boot from any of these ----
if [ "$(sget kern.safeboot)" = "1" ]; then
    log "safe boot: skipping M2 re-arm"
    exit 0
fi

bootargs="$("$SYSCTL_BIN" -n kern.bootargs 2>/dev/null || "$NVRAM_BIN" boot-args 2>/dev/null || true)"
case "$bootargs" in
    *-phxfboff*)
        log "-phxfboff present: skipping M2 re-arm"
        exit 0
        ;;
esac

if [ -e "$BOOT_OFF" ]; then
    log "phxboot-off present: skipping M2 re-arm"
    exit 0
fi

if [ ! -e "$M2_FLAG" ]; then
    log "opt-in $M2_FLAG absent: leaving single-shot M2 semantics"
    exit 0
fi

if [ "$DRY_RUN" != "1" ] && [ "$(id -u)" -ne 0 ]; then
    log "ERROR: must run as root"
    exit 1
fi

# Resolve the v2 gate once, before waiting on hardware.
if ! v2_gate_present; then
    if [ -e "$(dirname "$V2_GATE")/phx_v2_startup.py" ]; then
        log "v2 startup installed but gate absent: skipping M2 re-arm"
        exit 0
    fi
    V2_MODE="legacy"
elif load_v2_gate; then
    log "v2 gate configured: tool=$V2_TOOL config=$V2_CONFIG"
else
    V2_MODE="refuse"
    log "WARN: unusable v2 gate path $V2_GATE: M2 re-arm will be skipped"
fi

opted_in() {
    [ -e "$M2_FLAG" ] && [ ! -e "$BOOT_OFF" ] && [ ! -e "$GLOBAL_OFF" ]
}

hardware_ready() {
    [ ! -e "$PHXBOOT_MARK" ] && [ ! -e "$ZC_MARK" ] || return 1
    [ "$(sget debug.phxfb_hold)" = 0 ] && [ "$(sget debug.nmxaccel_headless)" = 0 ] || return 1
    [ "$(sget debug.nvaccelfb)" = 1 ] && [ "$(sget debug.nvaccel_iop)" = 1 ] || return 1
    [ "$(sget debug.phxagdc)" = 1 ] || return 1
    local frames registered piped published zc
    frames="$(sget debug.nvaccel_iop_ok_h0)"
    registered="$(sget debug.nvaccel_heads_registered)"
    piped="$(sget debug.nvaccel_heads_piped)"
    published="$(sget debug.nvaccel_heads_published)"
    is_int "$frames" && [ "$frames" -gt 0 ] || return 1
    is_int "$registered" && is_int "$piped" && is_int "$published" || return 1
    (( registered > 0 && piped > 0 && published > 0 && (registered & piped & published & 1) )) || return 1
    "$IOREG_BIN" -rc PhxAMDFB -d2 2>/dev/null | grep -q IOFramebufferUserClient || return 1
    "$IOREG_BIN" -rc NMXAccel -d0 2>/dev/null | grep -q NMXAccel || return 1
    zc="$(sget debug.phxfb_zerocopy)"
    if [ ! -e "$ZC_OFF" ] && [ -n "$zc" ] && [ "$zc_enabled" = 1 ]; then
        [ "$zc" = 1 ] && [ "$(sget debug.phx_surfshare)" = 1 ] &&
            [ "$(sget debug.nvaccel_iop_flip)" = 1 ] || return 1
    fi
}

stable_session() {
    local key value
    opted_in && hardware_ready || return 1
    [ "$(sget debug.nvaccel_iop_fail)" = "$failed_before" ] || return 1
    for key in phx_hang_kills phx_uma_vram_faults phx_pm_errors phx_soft_resets phxfb_zc_faults phx_vcn_resets phx_vcn_errors; do
        value="$(sget "debug.$key")"
        if [ -z "$value" ]; then
            case "$key" in
                phxfb_zc_faults) [ -z "$(sget debug.phxfb_zerocopy)" ] && continue ;;
                phx_vcn_resets|phx_vcn_errors) [ -z "$(sget debug.phx_vcn_decodes)" ] && continue ;;
            esac
        fi
        if [ "$value" != 0 ]; then
            log "fault check failed: debug.$key=$value"
            return 1
        fi
    done
    [ "$V2_MODE" = legacy ] || [ -f "$V2_GATE" ] || return 1
    [ "$(online_displays)" = "$main_before" ] &&
        [ "$(count_ws_reports)" = "$reports_before" ] &&
        [ "$("$PGREP_BIN" -x WindowServer 2>/dev/null)" = "$ws_before" ] && opted_in
}

# Do not open a CG connection while the panel is still held for the v2 runner.
zc_enabled=1
if [ -r "$CONF" ] && grep -Eq '^[[:space:]]*ZEROCOPY_ENABLE[[:space:]]*=[[:space:]]*0[[:space:]]*(#.*)?$' "$CONF"; then
    zc_enabled=0
fi
waited=0
while ! hardware_ready; do
    if ! opted_in || [ "$waited" -ge "$WAIT_MAX_S" ]; then
        log "M2 not active/ready after ${waited}s: skipping re-arm"
        exit 0
    fi
    sleep 2
    waited=$((waited + 2))
done
opted_in || exit 0
if [ "$V2_MODE" = legacy ]; then
    ws_before="$("$PGREP_BIN" -x WindowServer 2>/dev/null)" || exit 0
    reports_before="$(count_ws_reports)" || exit 0
    main_before="$(online_displays)" || exit 0
    failed_before="$(sget debug.nvaccel_iop_fail)"
else
    v2_gate || exit 0
fi
is_int "$ws_before" && [ "$ws_before" -gt 0 ] || exit 1
is_int "$main_before" && [ "$main_before" -gt 0 ] || exit 1
is_int "$reports_before" && [ "$reports_before" -ge 0 ] || exit 1
is_int "$failed_before" && [ "$failed_before" -ge 0 ] || exit 1

# A static login window may have zero flips. Check continuity throughout the window.
log "stabilizing ${STABLE_S}s: ws=$ws_before main=$main_before zc_flips=$(sget debug.phxfb_zc_flips)"
remaining="$STABLE_S"
while :; do
    # Synchronous flips can now be ready before phase 4 starts its own guard window.
    # Restart the entire stability interval once that transaction has finished.
    if [ -e "$ZC_MARK" ]; then
        opted_in && [ "$waited" -lt "$WAIT_MAX_S" ] || exit 0
        sleep 2
        waited=$((waited + 2))
        remaining="$STABLE_S"
        continue
    fi
    if ! stable_session; then
        log "ERROR: stabilization guard failed before M2 re-arm"
        exit 1
    fi
    [ "$remaining" -gt 0 ] || break
    step=2
    [ "$remaining" -lt 2 ] && step="$remaining"
    sleep "$step"
    remaining=$((remaining - step))
done

# ---- arm NVRAM: only now, on a verified stable M2 boot ----
if [ "$DRY_RUN" = "1" ]; then
    log "DRY_RUN: nvram phxfb-boot=1 && IONVRAM-FORCESYNCNOW-PROPERTY=phxfb"
    exit 0
fi

if ! "$NVRAM_BIN" phxfb-boot=1; then
    log "ERROR: failed to arm phxfb-boot"
    exit 1
fi
if opted_in && "$NVRAM_BIN" IONVRAM-FORCESYNCNOW-PROPERTY=phxfb && sync &&
    readback="$("$NVRAM_BIN" phxfb-boot 2>/dev/null)" &&
    printf '%s' "$readback" | grep -Eq '^phxfb-boot[[:space:]]+1$' && opted_in; then
    log "M2 REARM OK: phxfb-boot=1 committed (iop_ok=$(sget debug.nvaccel_iop_ok) zc=$(sget debug.phxfb_zerocopy) zc_flips=$(sget debug.phxfb_zc_flips) main=$main_before)"
    if [ -e "$M2_RETRY_MARK" ]; then
        rm -f "$M2_RETRY_MARK" 2>/dev/null || true
        log "M2 auto-retry succeeded; cleared $M2_RETRY_MARK"
    fi
    exit 0
fi

log "ERROR: M2 commit not verified, disarming"
rm -f "$M2_RETRY_MARK" 2>/dev/null || true
"$NVRAM_BIN" -d phxfb-boot
"$NVRAM_BIN" IONVRAM-FORCESYNCNOW-PROPERTY=phxfb
sync
exit 1
