# Source before building LiberNT on this Mac:  . tools/libernt-env.sh
# RosBE (LiberNT's toolchain, ~/.local/opt/rosbe), Homebrew's newer bison and
# flex ahead of macOS's old ones, and Python with mako/yaml/packaging.
_lx_here=$(cd "$(dirname "${BASH_SOURCE:-$0}")/.." 2>/dev/null && pwd)
[ -f "$_lx_here/tools/libernt-env.sh" ] || _lx_here=$HOME/liberoxs
. "$HOME/.local/opt/rosbe/rosbe-env.sh"
export PATH="$_lx_here/build/pyenv/bin:/opt/homebrew/opt/bison/bin:/opt/homebrew/opt/flex/bin:$PATH"
unset _lx_here
