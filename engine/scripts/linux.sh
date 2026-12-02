#!/usr/bin/env bash
# Builds, tests or runs the engine in the Linux toolchain container. CI runs
# exactly this, so a green run here means the same commands pass there.
#
#   engine/scripts/linux.sh test                            build + all tests with the linux-clang preset
#   engine/scripts/linux.sh serve                           run the built engine on 127.0.0.1:8081
#   engine/scripts/linux.sh contract                        run the built engine and check it against api/openapi.yaml
#   engine/scripts/linux.sh shell                           shell in the container
#   engine/scripts/linux.sh ai-live                         run the adversarial suite against the real model
#
# `serve` and `contract` use the binary that `test` built. `contract` needs
# Node.js and `npm ci` in api/ on the host.
#
# `serve` and `contract` run against a throwaway database of their own,
# poni_test_serve_<pid> or poni_test_contract_<pid>, made when the script
# starts and dropped when it exits, with
# development sign-in on: the contract check signs in and writes test rows,
# which must never land in the app's database. The tests make and drop
# databases of their own on the development server, as they do natively, so
# the server keeps nothing but the app's database, poni_gbp.
#
# Environment:
#   PONI_SKIP_IMAGE_BUILD=1   use the existing poni-gbp-toolchain image (CI builds it with a cache)
#   PONI_VCPKG_CACHE=<dir>    host directory for vcpkg's binary cache (default: a Docker volume)
#   PONI_LINUX_HTTP_PORT      host port for `serve` (default 8081)
#   PONI_LLM_DASHSCOPE_BASE_URL, PONI_LLM_DASHSCOPE_API_KEY   for `ai-live`: the provider's address and key (it calls the LLM,
#                             about 120 requests). PONI_AI_LIVE_MODEL picks another model
#   PONI_BUILD_JOBS=<n>       parallel compiles (default 4). If the compiler is "Killed", the
#                             container ran out of memory: use 2, or give Docker more than 4 GB
set -euo pipefail

command="${1:-test}"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
compose=(docker compose -f "${root}/deploy/docker-compose.dev.yml" --profile linux)

if [[ "${PONI_SKIP_IMAGE_BUILD:-0}" != "1" ]]; then
  "${compose[@]}" build engine-linux
fi

# The throwaway database of `serve` and `contract`, and what goes when the script exits.
# Every throwaway database on the server is named poni_test_*; the only other one is the app's, poni_gbp.
database="poni_test_${command}_$$"
container=""
cleanup() {
  if [[ -n "${container}" ]]; then docker rm -f "${container}" >/dev/null 2>&1 || true; fi
  "${compose[@]}" exec -T db dropdb -U poni --if-exists --force "${database}" >/dev/null 2>&1 || true
}
make_database() {
  "${compose[@]}" up -d --wait db >/dev/null
  trap cleanup EXIT
  "${compose[@]}" exec -T db createdb -U poni "${database}"
}
database_url="postgresql://poni:poni@db:5432/${database}"

case "${command}" in
  test)  exec "${compose[@]}" run --rm -T engine-linux test ;;
  serve)
    make_database
    "${compose[@]}" run --rm -T --service-ports -e PONI_DATABASE_URL="${database_url}" engine-linux serve
    ;;
  contract)
    port="${PONI_LINUX_HTTP_PORT:-8081}"
    name="poni-gbp-engine-contract"
    docker rm -f "${name}" >/dev/null 2>&1 || true
    make_database
    container="${name}"
    "${compose[@]}" run -d -T --service-ports --name "${name}" -e PONI_DATABASE_URL="${database_url}" engine-linux serve >/dev/null
    for _ in $(seq 1 30); do
      curl -fs -o /dev/null "http://127.0.0.1:${port}/api/health" && break
      sleep 1
    done
    # The database is migrated and seeded by the time the engine answers. Made-up rows give the
    # check a location and reviews to validate (there is no Google here).
    "${compose[@]}" exec -T db psql -q -U poni -d "${database}" -v ON_ERROR_STOP=1 < "${root}/api/scripts/contract-seed.sql"
    status=0
    PONI_API_BASE_URL="http://127.0.0.1:${port}" PONI_CONTRACT_REQUIRE_DATA=1 \
      npm --prefix "${root}/api" run -s check:contract || status=$?
    if [[ ${status} -ne 0 ]]; then docker logs "${name}" 2>&1 | tail -n 40; fi
    exit "${status}"
    ;;
  shell) exec "${compose[@]}" run --rm engine-linux shell ;;
  ai-live) exec "${compose[@]}" run --rm -T engine-linux ai-live ;;
  *) echo "usage: linux.sh test|serve|contract|shell|ai-live" >&2; exit 2 ;;
esac
