#!/usr/bin/env bash
# Wrapper for running SDK benchmark cells against the ON binary.
# The default dev-unix-wsupload build has MEGA_BENCH_FRAMEWORK_ENABLED=OFF, so
# bench_report_<PID>.{json,jsonl} are never emitted from it. Use this script (or
# the dev-unix-wsupload-benchOn preset directly) for any benchmarking work.
# Artifacts land under pid_<PID>/bench_reports/.
#
# Usage:
#   bash tests/integration/run_bench.sh '<gtest_filter>' [repeat]
#   bash tests/integration/run_bench.sh --rr <cell> <n> [restore|fresh] [K=V ...]
#       restart-resume (RR) family, SDK-6775: n samples of one RR cell through the
#       two-process driver (see "Restart-resume (RR) family" in BENCHMARKS.md); with a
#       binary built without MEGA_USE_WSUPLOAD the cells GRestore, GRestore_C3, G8, RFast and
#       RSlow run the HTTP-upload (legacy) driver SdkRrLegacyTest.G_Restore (arm "legacy")
#
# Overrides:
#   BENCH_BUILD_DIR  path to a build dir compiled with MEGA_BENCH_FRAMEWORK_ENABLED=ON
#                    (default: $HOME/repo/build-sdk-dev-unix-wsupload-benchOn)
#   USERAGENT        --USERAGENT value (default: JenkinsCanSpam-SDK)
#   BENCH_COLLECT_DIR if set, copy the produced bench_report_<PID>.{jsonl,json}
#                    to this dir under a UTC-timestamped name (stable path for
#                    the candidate-then-develop comparison sequence); --rr mode
#                    writes its rr_<cell>_<twin>.jsonl (stream) and rr_<cell>_<twin>.json
#                    (consolidated; the file a manifest names) there (default
#                    $HOME/mega_tests/rr_bench)
#   RR_WORK_DIR      --rr mode: parent of the per-sample stage directories
#                    (default $HOME/mega_tests/rr_work; kept only with RR_KEEP=1)
#   RR_SHAPE         --rr mode: netem profile of the measured process instead of the
#                    cell's registered one ("none" = unshaped)

set -euo pipefail

BENCH_BUILD_DIR="${BENCH_BUILD_DIR:-${HOME}/repo/build-sdk-dev-unix-wsupload-benchOn}"
USERAGENT="${USERAGENT:-JenkinsCanSpam-SDK}"
BIN="${BENCH_BUILD_DIR}/tests/integration/test_integration"

if [[ $# -lt 1 ]]; then
    echo "Usage: $0 '<gtest_filter>' [repeat] | --rr <cell> <n> [restore|fresh] [K=V ...]" >&2
    exit 2
fi

# --- Restart-resume (RR) family (SDK-6775): two-process driver -------------------------------
# The restore twin runs two test_integration processes per sample: process 1 stages the
# cell's files and hard-quits (unshaped), process 2 restores them under the cell's netem shape and
# is the measured one (its rss_max_kb and the rss_delta_kb / CPU baseline at the release point).
# The fresh twin uploads the same files in one process under the same shape. Each sample appends
# one JSON row to rr_<cell>_<twin>.jsonl; every row carries cell_id "RR_<cell>:<twin>" and the
# driver refuses to mix two cell ids in one file. After each sample it rewrites
# rr_<cell>_<twin>.json = {"schema_version":3,"cells":[rows]}, the consolidated form of the bench
# reports (bench_report_<PID>.json), which aggregate_bench.py and rss_equiv_check.py load at any n
# (they read a one-line JSONL as a JSON document and find no row). A binary without the WS restore cells (built
# without MEGA_USE_WSUPLOAD) runs the HTTP-upload driver of the same scenario for the G_Restore
# cells: the same row schema and cell id, arm "legacy", the WS axes as structural zeros.
rr_main() {
    local cell="${1:-}" n="${2:-}" twin="restore"
    if [[ -z "${cell}" || ! "${n}" =~ ^[1-9][0-9]*$ ]]; then
        echo "Usage: $0 --rr <cell> <n> [restore|fresh] [K=V ...]" >&2
        exit 2
    fi
    shift 2
    if [[ "${1:-}" == "restore" || "${1:-}" == "fresh" ]]; then
        twin="$1"
        shift
    fi
    local gtest shape
    local -a params
    case "${cell}" in
        GRestore)    gtest=G_Restore;  shape=rr20m; params=(R6775_N=25 R6775_C=8 R6775_S_MIB=24 R6775_PRE_MIB=5 R6775_W_S=480) ;;
        GRestore_C3) gtest=G_Restore;  shape=rr20m; params=(R6775_N=25 R6775_C=3 R6775_S_MIB=24 R6775_PRE_MIB=5 R6775_W_S=480) ;;
        G8)          gtest=G_Restore;  shape=rr1m;  params=(R6775_N=4 R6775_C=8 R6775_S_MIB=8 R6775_PRE_MIB=5 R6775_W_S=480) ;;
        RFast)       gtest=G_Restore;  shape=none;  params=(R6775_N=20 R6775_C=8 R6775_S_MIB=20 R6775_PRE_MIB=5 R6775_W_S=480) ;;
        RSlow)       gtest=G_Restore;  shape=rr10m; params=(R6775_N=20 R6775_C=8 R6775_S_MIB=50 R6775_PRE_MIB=5 R6775_W_S=1200) ;;
        GMixed)      gtest=G_Mixed;    shape=rr20m; params=(R6775_N=12 R6775_C=8 R6775_MIXED_CLASSES=2 R6775_PRE_MIB=2 R6775_W_S=480) ;;
        BMixclass)   gtest=B_Mixclass; shape=rr20m; params=(R6775_N=6 R6775_C=8 R6775_S_MIB=24 R6775_PRE_MIB=5 R6775_W_S=480) ;;
        Mixed)       gtest=RR_Mixed;   shape=rr20m; params=(R6775_EXTENDED=1 R6775_N=20 R6775_C=8 R6775_S_MIB=24 R6775_PRE_MIB=5 R6775_SMALL_N=1000 R6775_SMALL_KIB=128 R6775_W_S=1200) ;;
        *)
            echo "ERROR: unknown RR cell '${cell}' (GRestore GRestore_C3 G8 RFast RSlow GMixed BMixclass Mixed)" >&2
            exit 2
            ;;
    esac
    shape="${RR_SHAPE:-${shape}}"
    if [[ ! -x "${BIN}" ]]; then
        echo "ERROR: binary not found at ${BIN}" >&2
        exit 1
    fi
    has_test() {
        "${BIN}" --gtest_list_tests --gtest_filter="$1.$2" 2>/dev/null | grep -q "^  $2\b"
    }
    local suite=SdkWsUploadRestoreTest arm_default=a2
    if ! has_test "${suite}" "${gtest}"; then
        if [[ "${gtest}" == "G_Restore" ]] && has_test SdkRrLegacyTest G_Restore; then
            suite=SdkRrLegacyTest
            arm_default=legacy
        else
            echo "ERROR: ${BIN} has no SdkWsUploadRestoreTest.${gtest} (needs MEGA_USE_WSUPLOAD and a Debug build;" \
                 "a build without MEGA_USE_WSUPLOAD runs the G_Restore cells only)." >&2
            exit 1
        fi
    fi
    local bindir netem out_dir work jsonl cell_id
    bindir="$(dirname "${BIN}")"
    netem="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)/scripts/ci/netem_profile.sh"
    out_dir="${BENCH_COLLECT_DIR:-${HOME}/mega_tests/rr_bench}"
    work="${RR_WORK_DIR:-${HOME}/mega_tests/rr_work}"
    mkdir -p "${out_dir}" "${work}"
    jsonl="${out_dir}/rr_${cell}_${twin}.jsonl"
    local consolidated="${jsonl%.jsonl}.json"
    cell_id="RR_${cell}:${twin}"
    if [[ -s "${jsonl}" ]] && grep -v -F "\"cell_id\":\"${cell_id}\"" "${jsonl}" | grep -q .; then
        echo "ERROR: ${jsonl} holds rows of another cell id; refusing to mix them with ${cell_id}" >&2
        exit 1
    fi
    if [[ -f "${bindir}/environment2.txt" ]]; then
        set -a
        # shellcheck disable=SC1091
        source "${bindir}/environment2.txt"
        set +a
    fi
    local -a common=(R6775_LOCAL=1 "R6775_ARM=${R6775_ARM:-${arm_default}}" "R6775_RR_CELL=${cell}"
                     "R6775_ACCOUNT=${R6775_ACCOUNT:-2}" "${params[@]}" "$@")
    local -a gargs=(--CI --COUT --USERAGENT:"${USERAGENT}" --gtest_filter="${suite}.${gtest}")
    # The measured process: under netem (scripts/ci/netem_profile.sh forwards only MEGA_* through
    # sudo, so the cell's R6775_* travel as `env` arguments).
    measured() {
        if [[ "${shape}" == "none" ]]; then
            env -C "${bindir}" "$@" ./test_integration "${gargs[@]}"
        else
            "${netem}" --profile "${shape}" -- env -C "${bindir}" "$@" ./test_integration "${gargs[@]}"
        fi
    }
    echo "[run_bench] $(date -u +%Y-%m-%dT%H:%M:%SZ) RR cell=${cell} twin=${twin} n=${n} shape=${shape} test=${suite}.${gtest} jsonl=${jsonl}"
    local i dir rows_before rc=0
    for ((i = 1; i <= n; ++i)); do
        rows_before=$(grep -c . "${jsonl}" 2>/dev/null || true)
        if [[ "${twin}" == "restore" ]]; then
            dir="${work}/${cell}_${i}_$(date -u +%Y%m%dT%H%M%SZ)_$$"
            mkdir -p "${dir}"
            chmod 700 "${dir}"
            echo "[run_bench] RR ${cell_id} sample ${i}/${n}: stage (process 1, unshaped) dir=${dir}"
            if ! env -C "${bindir}" "${common[@]}" R6775_PHASE=stage "R6775_DIR=${dir}" \
                    ./test_integration "${gargs[@]}"; then
                echo "ERROR: RR ${cell_id} sample ${i}: stage failed (dir kept: ${dir})" >&2
                rc=1
                continue
            fi
            echo "[run_bench] RR ${cell_id} sample ${i}/${n}: restore (process 2, measured)"
            if ! measured "${common[@]}" R6775_PHASE=restore "R6775_DIR=${dir}" "R6775_OUT_JSON=${jsonl}"; then
                rc=1
            fi
            [[ "${RR_KEEP:-0}" == 1 || ${rc} -ne 0 ]] || rm -rf "${dir}"
        else
            echo "[run_bench] RR ${cell_id} sample ${i}/${n}: fresh twin (one process, measured)"
            if ! measured "${common[@]}" R6775_TWIN=fresh "R6775_OUT_JSON=${jsonl}"; then
                rc=1
            fi
        fi
        if [[ $(grep -c . "${jsonl}" 2>/dev/null || true) -le ${rows_before:-0} ]] ||
           ! tail -1 "${jsonl}" | grep -q -F "\"cell_id\":\"${cell_id}\""; then
            echo "ERROR: RR ${cell_id} sample ${i}: no row with that cell id was written" >&2
            rc=1
        fi
        if [[ -s "${jsonl}" ]]; then
            { printf '{"schema_version":3,"cells":['; grep -v '^[[:space:]]*$' "${jsonl}" | paste -sd, -; printf ']}\n'; } \
                > "${consolidated}.tmp" && mv "${consolidated}.tmp" "${consolidated}"
        fi
    done
    echo "[run_bench] $(date -u +%Y-%m-%dT%H:%M:%SZ) RR cell=${cell} twin=${twin} done rc=${rc} rows=$(grep -c . "${jsonl}" 2>/dev/null || true) jsonl=${jsonl} json=${consolidated}"
    return ${rc}
}

if [[ "$1" == "--rr" ]]; then
    shift
    rr_main "$@"
    exit $?
fi

if [[ ! -x "${BIN}" ]]; then
    echo "ERROR: bench binary not found at ${BIN}" >&2
    echo "Build with:" >&2
    echo "  cmake --preset dev-unix-wsupload-benchOn" >&2
    echo "  cmake --build ${BENCH_BUILD_DIR} -j16 --target=test_integration" >&2
    exit 1
fi

# Sanity: bench cells only register when MEGA_BENCH_FRAMEWORK_ENABLED=ON.
if ! "${BIN}" --gtest_list_tests 2>/dev/null | grep -q '^SdkBenchmark'; then
    echo "ERROR: bench binary at ${BIN} does not expose SdkBenchmark* cells." >&2
    echo "Confirm it was built with -DMEGA_BENCH_FRAMEWORK_ENABLED=ON." >&2
    exit 1
fi

filter="$1"
repeat="${2:-1}"

cd "$(dirname "${BIN}")"

if [[ -f environment2.txt ]]; then
    set -a
    # shellcheck disable=SC1091
    source ./environment2.txt
    set +a
fi

echo "[run_bench] $(date -u +%Y-%m-%dT%H:%M:%SZ) starting filter='${filter}' repeat=${repeat} bin=${BIN}"

"${BIN}" \
    --CI --COUT \
    --USERAGENT:"${USERAGENT}" \
    --gtest_filter="${filter}" \
    --gtest_repeat="${repeat}"

echo "[run_bench] $(date -u +%Y-%m-%dT%H:%M:%SZ) finished filter='${filter}'"

echo
echo "Latest bench_reports:"
latest_json=$(ls -t "${HOME}/mega_tests/pid_"*"/bench_reports/bench_report_"*".json" 2>/dev/null | head -1 || true)
latest_jsonl=$(ls -t "${HOME}/mega_tests/pid_"*"/bench_reports/bench_report_"*".jsonl" 2>/dev/null | head -1 || true)
if [[ -n "${latest_json}" ]]; then
    echo "  json:  ${latest_json}"
fi
if [[ -n "${latest_jsonl}" ]]; then
    echo "  jsonl: ${latest_jsonl}"
fi
# Optional stable-location copy for the candidate-then-develop sequence: set
# BENCH_COLLECT_DIR to copy the freshly-produced JSONL out of the easily-lost
# pid_<PID>/ dir under a UTC-timestamped name.
if [[ -n "${BENCH_COLLECT_DIR:-}" && -n "${latest_jsonl}" ]]; then
    mkdir -p "${BENCH_COLLECT_DIR}"
    stamp=$(date -u +%Y%m%dT%H%M%SZ)
    cp "${latest_jsonl}" "${BENCH_COLLECT_DIR}/bench_report_${stamp}.jsonl"
    [[ -n "${latest_json}" ]] && cp "${latest_json}" "${BENCH_COLLECT_DIR}/bench_report_${stamp}.json"
    echo "  collected -> ${BENCH_COLLECT_DIR}/bench_report_${stamp}.jsonl"
fi
if [[ -z "${latest_json}" && -z "${latest_jsonl}" ]]; then
    echo "  (none found — verify MEGA_BENCH_FRAMEWORK_ENABLED=ON and that bench cells were exercised)"
fi
