#!/usr/bin/env sh

# Treeland selects Vulkan/GLES2/Pixman itself, based on the GPU that the
# compositor actually runs on. Do not override WLR_RENDERER here; users can
# still export it manually for troubleshooting, and the compositor reports
# both the selected backend and the user override to journald.
#
# Keep a small subprocess preflight for the historical VirtualBox/no-3D EGL
# crash. eglInitialize() can abort the process instead of returning an error,
# so the real compositor must not be the first process to try it when no
# explicit backend was requested.
script_path=$(realpath "$(dirname "$0")")
cmd="$script_path/treeland"

if [ -z "${WLR_RENDERER:-}" ] && [ -z "${QSG_RHI_BACKEND:-}" ] && [ -z "${QT_QUICK_BACKEND:-}" ]; then
    output=$("$cmd" --try-exec "$@" 2>&1)
    status=$?
    if [ "$status" -ne 0 ] && echo "$output" | grep -q "failed to create dri2 screen"; then
        echo "Treeland failed to initialize EGL, falling back to the pixman renderer." >&2
        export WLR_RENDERER=pixman
    fi
fi

# Use exec to replace the current process instead of creating a subprocess.
# This ensures treeland directly replaces the treeland.sh process, avoiding
# dual processes.
exec "$cmd" "$@"
