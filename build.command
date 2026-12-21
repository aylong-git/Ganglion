#!/bin/bash
cd "$(dirname "$0")"

# Double-clicking this file opens a Terminal window. Close that window after
# the app quits. Leave the window up when the build fails, until Return.
close_this_terminal() {
    if [ "${TERM_PROGRAM:-}" != "Apple_Terminal" ]; then
        return 0
    fi
    local tty_name
    tty_name="$(tty 2>/dev/null || true)"
    if [ -z "$tty_name" ]; then
        return 0
    fi
    nohup osascript - "$tty_name" >/dev/null 2>&1 <<'EOF' &
on run argv
    set targetTty to item 1 of argv
    delay 0.4
    tell application "Terminal"
        repeat with w in windows
            try
                if (tty of selected tab of w) is equal to targetTty then
                    close w saving no
                    exit repeat
                end if
            end try
        end repeat
    end tell
end run
EOF
    disown || true
}

./build.sh
status=$?
if [ "$status" -ne 0 ]; then
    echo
    echo "Build failed. Press Return to close this window."
    read -r _
fi
close_this_terminal
exit "$status"
