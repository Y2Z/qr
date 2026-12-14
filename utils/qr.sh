#!/bin/sh

DOCKER=docker

if command -v podman > /dev/null 2>&1; then
    DOCKER=podman
fi

# Allocate a TTY only when both stdin and stdout are terminals so binary
# data piped on stdin is never altered by TTY line discipline.
# Note: pass secrets on stdin rather than as arguments so they do not
# appear in container inspection metadata or daemon logs.
TTY_FLAG=
if [ -t 0 ] && [ -t 1 ]; then
    TTY_FLAG=-t
fi

exec "$DOCKER" run --rm -i $TTY_FLAG y2z/qr "$@"
