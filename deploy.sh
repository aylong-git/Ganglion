#!/bin/bash
# Build Ganglion SSVEP and write a clean runtime folder to dist/Ganglion_SSVEP.

set -euo pipefail

cd "$(dirname "$0")"
ROOT="$(pwd)"

echo "========================================="
echo "Packaging Ganglion SSVEP Interface (macOS)"
echo "========================================="

"$ROOT/build.sh" --build-only

echo "Creating the clean deploy folder..."
cmake --build "$ROOT/build" --config Release --target deploy

echo "========================================="
echo "Deploy folder: $ROOT/dist/Ganglion_SSVEP"
echo "Run Ganglion_SSVEP from that folder."
echo "========================================="
