#!/usr/bin/env bash
# Served at /install.sh and shipped as bin/kdj. Keep this compatible with Bash 3.2.
set -euo pipefail

fail() {
    printf 'kdj: %s\n' "$*" >&2
    exit 1
}

fetch() {
    curl -q -fsSL --proto '=https' --proto-redir '=https' --retry 3 --connect-timeout 15 "$@"
}

release_tag() {
    local tag=$1 url
    if [[ $tag == latest ]]; then
        # Resolve once so the manifest and archive always refer to the same release.
        url=$(fetch -I -o /dev/null -w '%{url_effective}' "$releases/latest") || exit 1
        [[ $url == "$releases/tag/"* ]] || fail "Cannot resolve the latest GitHub release."
        tag=${url##*/}
    fi
    [[ $tag =~ ^v?[0-9]+\.[0-9]+\.[0-9]+$ ]] || fail "Expected a version such as v0.1.23."
    printf 'v%s\n' "${tag#v}"
}

check_layout() {
    local directory=$1 tool
    for tool in kdj mamba lakers heli lsp; do
        [[ -f $directory/bin/$tool && -x $directory/bin/$tool ]] ||
            fail "$tag is missing bin/$tool. Choose a complete KDJ release."
    done
    [[ -d $directory/stdlib ]] || fail "$tag is missing stdlib/."
    [[ -f $directory/VERSION && $(cat "$directory/VERSION") == "${tag#v}" ]] ||
        fail "The package version does not match $tag."
}

download_release() {
    local package="jvav-toolchain-$platform" url="$releases/download/$tag"
    local archive="$package.tar.gz" expected actual
    printf 'Downloading KDJ %s (%s)...\n' "$tag" "$platform"
    fetch -o "$stage/SHA256SUMS" "$url/SHA256SUMS"
    expected=$(awk -v file="$archive" '$2 == file { print $1 }' "$stage/SHA256SUMS")
    [[ $expected =~ ^[0-9a-f]{64}$ ]] || fail "Missing or invalid checksum for $archive."
    fetch -o "$stage/$archive" "$url/$archive"
    if command -v sha256sum >/dev/null; then
        actual=$(sha256sum < "$stage/$archive")
    else
        actual=$(shasum -a 256 < "$stage/$archive")
    fi
    [[ ${actual%% *} == "$expected" ]] || fail "Checksum mismatch for $archive."
    tar -xzf "$stage/$archive" -C "$stage"
    check_layout "$stage/$package"
    mv "$stage/$package" "$destination"
}

configure_path() {
    local profile='' shell=${SHELL:-} line='export PATH="$HOME/.kdj/current/bin:$PATH"'
    case ":${PATH:-}:" in *":$root/current/bin:"*) return ;; esac
    if [[ ${KDJ_NO_MODIFY_PATH:-0} != 1 ]]; then
        case ${shell##*/} in
            zsh) profile="${ZDOTDIR:-$HOME}/.zshrc" ;;
            bash)
                profile="$HOME/.bashrc"
                if [[ $platform == macos-* ]]; then
                    profile="$HOME/.profile"
                    if [[ -f $HOME/.bash_profile ]]; then profile="$HOME/.bash_profile"
                    elif [[ -f $HOME/.bash_login ]]; then profile="$HOME/.bash_login"
                    fi
                fi
                ;;
        esac
    fi
    if [[ -n $profile ]] && ! grep -Fqx "$line" "$profile" 2>/dev/null; then
        if printf '\n# KDJ\n%s\n' "$line" >> "$profile"; then
            printf 'Added KDJ to %s.\n' "$profile"
        else
            printf 'Could not update %s. Add the export below manually.\n' "$profile" >&2
        fi
    fi
    printf 'To use KDJ in this terminal, run\n  %s\n' "$line"
}

cleanup() {
    if [[ -n ${stage:-} ]]; then rm -rf -- "$stage"; fi
    rmdir "$root/.installing"
}

main() {
    releases=https://github.com/heckerpowered/Jvav/releases
    root="${HOME:?HOME must be set}/.kdj"
    local update=false
    if [[ ${0##*/} == kdj ]]; then
        local bin
        bin=$(cd -P "$(dirname "$0")" && pwd)
        case ${1:-} in
            update)
                [[ "$bin" -ef "$root/current/bin" ]] ||
                    fail "This copy is not managed by ~/.kdj. Use the installer at https://jvav.heckerpowered.net/install.sh."
                update=true
                shift ;;
            --version|version)
                local version=development
                if [[ -f $bin/../VERSION ]]; then version=$(cat "$bin/../VERSION"); fi
                printf 'KDJ %s\n' "$version"
                return ;;
            ''|-h|--help) printf 'usage: kdj update [VERSION] | kdj --version\n'; return ;;
            *) fail "Unknown command '$1'. See kdj --help." ;;
        esac
    fi
    [[ $# -le 1 ]] || fail "Expected at most one release version."
    case "$(uname -s)-$(uname -m)" in
        Linux-x86_64) platform=linux-x64 ;;
        Darwin-arm64) platform=macos-arm64 ;;
        *) fail "No Bash installer for this platform. See $releases." ;;
    esac

    tag=$(release_tag "${1:-latest}")
    target="versions/$tag-$platform"
    destination="$root/$target"
    mkdir -p "$root/versions"
    mkdir "$root/.installing" 2>/dev/null || fail "Cannot acquire $root/.installing. Another install may be running."
    stage=''
    trap cleanup EXIT
    trap 'exit 130' INT
    trap 'exit 143' TERM
    stage=$(mktemp -d "$root/.stage.XXXXXXXX")
    [[ ! -e $root/current || -L $root/current ]] || fail "$root/current is not a symbolic link."
    if [[ -e $destination ]]; then
        check_layout "$destination"
    else
        download_release
    fi
    if [[ -L $root/current && $(readlink "$root/current") == "$target" ]]; then
        printf 'KDJ %s is already installed.\n' "$tag"
    else
        # Replace the symlink itself in one rename, never its target directory.
        ln -s "$target" "$stage/current"
        case $platform in
            macos-*) mv -fh "$stage/current" "$root/current" ;;
            linux-*) mv -Tf "$stage/current" "$root/current" ;;
        esac
        printf 'Installed KDJ %s in %s.\n' "$tag" "$destination"
    fi
    if [[ $update == false ]]; then configure_path; fi
}

# Do not begin installation until the complete script has arrived over stdin.
main "$@"
