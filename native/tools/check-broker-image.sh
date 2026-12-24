#!/usr/bin/env bash
# SPDX-License-Identifier: MPL-2.0
# A private network namespace, disposable keys and an empty volume per run.
set -euo pipefail
repo="$(cd "$(dirname "$0")/../.." && pwd)"
out="${ARC_BUILD:-$repo/target/native-linux}"
tag="${1:-desktoparc-broker:trial}"
tools=$(cat "$out/image.id")
volume=$(docker volume create)
server=""
cleanup() {
    if [[ -n "$server" ]]; then docker rm -f "$server" >/dev/null; fi
    docker volume rm "$volume" >/dev/null
}
trap cleanup EXIT
docker run --network=none --rm -v "$volume:/test" "$tools" bash -ec '
    cd /test
    printf "%s\n" "listen = \"127.0.0.1:18443\"" "public_url = \"https://127.0.0.1:18443\"" \
        "database = \"/data/account.sqlite\"" "[tls]" "certificate = \"/data/cert.pem\"" "key = \"/data/key.pem\"" > broker.toml
    chown -R 10001:10001 /test
'
run=(docker run --network=none --read-only --cap-drop=ALL --security-opt=no-new-privileges -v "$volume:/data" -v "$volume:/config:ro")
"${run[@]}" --rm "$tag" certificate --name localhost --name 127.0.0.1 --certificate /data/cert.pem --key /data/key.pem
printf 'test-only-password\n' | "${run[@]}" -i --rm "$tag" account add --email demo@example.test --name Demo
server=$("${run[@]}" -d "$tag")
docker run --rm --network="container:$server" --user=10001:10001 -v "$volume:/test" "$tools" python3 -c '
import ssl, http.client, time
ctx = ssl.create_default_context(cafile="/test/cert.pem")
for _ in range(50):
    try:
        conn = http.client.HTTPSConnection("localhost",18443,context=ctx,timeout=3)
        conn.request("GET","/login")
        response = conn.getresponse()
        if response.status != 200 or b"Sign in" not in response.read():
            raise SystemExit("login page failed")
        print("TLS login page passed")
        break
    except ConnectionRefusedError:
        time.sleep(.1)
else:
    raise SystemExit("no listener")
'
docker stop "$server" >/dev/null
test "$(docker inspect --format '{{.State.ExitCode}}' "$server")" = 0
"${run[@]}" --rm "$tag" account list | grep -F 'demo@example.test'
