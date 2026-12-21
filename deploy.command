#!/bin/bash
cd "$(dirname "$0")"
./deploy.sh
status=$?
if [ "$status" -ne 0 ]; then
    echo
    echo "Deploy failed. Press Return to close this window."
    read -r _
fi
exit "$status"
