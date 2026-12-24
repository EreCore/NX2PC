# SPDX-License-Identifier: GPL-2.0-or-later
# Ensure NX2PC driver/diagnostic CLI tools are always in PATH for all shells.
case ":$PATH:" in
    *:/usr/lib/nx2linux/bin:*) ;;
    *) PATH="/usr/lib/nx2linux/bin:${PATH}" ;;
esac
case ":$PATH:" in
    *:/usr/local/bin:*) ;;
    *) PATH="${PATH}:/usr/local/bin" ;;
esac
export PATH
if [ -z "${XDG_RUNTIME_DIR:-}" ] && [ -S /run/user/0/pulse/native ]; then
    export XDG_RUNTIME_DIR=/run/user/0
fi
