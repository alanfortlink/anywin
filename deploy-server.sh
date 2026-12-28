#!/bin/bash
# Build and install the server side. Running apps stay up; restart the service to use a new server.
set -euo pipefail
host=${1:?usage: ./deploy-server.sh HOST   (from ~/.ssh/config)}
here=$(cd "$(dirname "$0")" && pwd)
rsync -az --delete --exclude build "$here/server" "$here/shared" "$host:.local/share/anywin-src/"
ssh "$host" 'cd ~/.local/share/anywin-src/server && make -s install'
