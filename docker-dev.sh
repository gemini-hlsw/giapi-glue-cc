#!/usr/bin/env bash
# Run the giapi-glue-cc Docker image with this checkout's src/examples mounted, so
# examples edited on the host are compiled and run inside the container.
#
# Usage: ./docker-dev.sh [--broker] [command...]
#   no command   open a shell in src/examples
#   command      run it in src/examples, e.g. "make status" or "./status"
#   --broker     use a throwaway ActiveMQ container instead of a GMP on this machine
#   GMP_HOST     broker host as seen from the container (default: host.docker.internal)
#   IMAGE        image to run (default: giapi-glue-cc)
#   DHS_DIR      folder shared with GMP at the same path, set it to the GMP's
#                DHS_SCIENCE_DATA_PATH (default: /tmp)
set -euo pipefail

IMAGE=${IMAGE:-giapi-glue-cc}
DHS_DIR=${DHS_DIR:-/tmp}
ROOT=$(cd "$(dirname "$0")" && pwd)
WORKDIR=/home/software/giapi-glue-cc
NETWORK=giapi-net
BROKER=giapi-broker

use_broker=false
if [[ "${1:-}" == "--broker" ]]; then
    use_broker=true
    shift
fi

if [[ $# -eq 0 ]]; then
    cmd="exec bash"
else
    cmd="exec $(printf '%q ' "$@")"
fi

net_args=()
if $use_broker; then
    docker network inspect "$NETWORK" >/dev/null 2>&1 || docker network create "$NETWORK" >/dev/null
    if ! docker ps --format '{{.Names}}' | grep -qx "$BROKER"; then
        docker start "$BROKER" >/dev/null 2>&1 \
            || docker run -d --name "$BROKER" --network "$NETWORK" apache/activemq-classic >/dev/null
        echo "Waiting for the broker to start..."
        sleep 15
    fi
    GMP_HOST=$BROKER
    net_args=(--network "$NETWORK")
fi
GMP_HOST=${GMP_HOST:-host.docker.internal}

tty_args=(-i)
[[ -t 0 ]] && tty_args=(-it)

# Empty-array expansion guarded for macOS bash 3.2 under set -u
docker run "${tty_args[@]}" --rm ${net_args[@]+"${net_args[@]}"} \
    -v "$ROOT/src/examples:$WORKDIR/src/examples" \
    -v "$DHS_DIR:$DHS_DIR" \
    -w "$WORKDIR/src/examples" \
    -e GMP_CONFIGURATION=/home/software/gmp.properties \
    --entrypoint /bin/bash "$IMAGE" \
    -c "echo gmp.hostname=$GMP_HOST > /home/software/gmp.properties && $cmd"
