#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Runs a command in a fresh container of a system, its image pulled from
# whichever of its registries answers:
#   packaging/ci/in-image.sh SYSTEM COMMAND
# SYSTEM is debian:TAG, ubuntu:TAG, archlinux, fedora:TAG or opensuse-tumbleweed.
# The command runs as root with sh -e, in this folder (mounted at the same
# path), so what it writes here stays for the steps after it.
#
# Why: a job's `container:` is pulled from one registry, once, and a registry
# that refuses GitHub's runners fails the job before it starts (Docker Hub on
# 2026-12-16; Amazon's mirror of it, "Data limit exceeded", on 2026-12-28,
# which failed Flamingo Files 0.2.17's .deb). Here each image has several sources (its
# distribution's own registry, Amazon's and Google's mirrors of Docker Hub,
# Docker Hub itself, Quay where the distribution publishes there), tried in
# turn, three rounds with a pause between them.
set -eu
[ $# -eq 2 ] || { echo "usage: $0 SYSTEM COMMAND" >&2; exit 2; }
SYSTEM=$1 CMD=$2
case "$SYSTEM" in
    debian:*|ubuntu:*)
        name=${SYSTEM%%:*} tag=${SYSTEM#*:}
        sources="public.ecr.aws/docker/library/$name:$tag mirror.gcr.io/library/$name:$tag docker.io/library/$name:$tag" ;;
    archlinux)
        sources="ghcr.io/archlinux/archlinux:latest mirror.gcr.io/library/archlinux:latest docker.io/library/archlinux:latest public.ecr.aws/docker/library/archlinux:latest" ;;
    fedora:*)
        tag=${SYSTEM#*:}
        sources="registry.fedoraproject.org/fedora:$tag quay.io/fedora/fedora:$tag mirror.gcr.io/library/fedora:$tag docker.io/library/fedora:$tag" ;;
    opensuse-tumbleweed)
        sources="registry.opensuse.org/opensuse/tumbleweed:latest mirror.gcr.io/opensuse/tumbleweed:latest docker.io/opensuse/tumbleweed:latest" ;;
    *) echo "in-image.sh: no sources known for $SYSTEM" >&2; exit 2 ;;
esac

image=
for round in 1 2 3; do
    for s in $sources; do
        echo "::group::pull $s"
        if docker pull --quiet "$s"; then
            image=$s
            echo "::endgroup::"
            break 2
        fi
        echo "::endgroup::"
        echo "::warning::$s could not be pulled (round $round)"
    done
    [ "$round" = 3 ] || sleep $((round * 30))
done
[ -n "$image" ] || { echo "::error::no registry gave $SYSTEM"; exit 1; }
echo "== $SYSTEM from $image"

# Downloads inside the build fail too: a mirror out of step with its index
# ("digest-mismatch", Flamingo Files 0.2.18's openSUSE install test) or a server's
# error (wget's exit 8, its AppImage's tools). Each package manager
# and wget is given a stand-in in /usr/local/bin (ahead of /usr/bin) that
# runs it again, three times over, a minute apart at most, refreshing a
# package manager's index between tries. (Not curl: a script piped from it
# into sh would get a broken one twice.)
PRELUDE='for n in zypper dnf pacman apt-get wget; do
    real=$(command -v "$n" 2>/dev/null) || real=
    case "$real" in /usr/local/bin/*) continue ;; esac
    # (wget is often installed by the build itself, after this)
    [ -n "$real" ] || { [ "$n" = wget ] && real=/usr/bin/wget; } || continue
    mkdir -p /usr/local/bin
    cat > "/usr/local/bin/$n" <<EOF
#!/bin/sh
for try in 1 2 3; do
    "$real" "\$@" && exit 0
    code=\$?
    [ \$try = 3 ] && exit \$code
    echo "::warning::$n failed (exit \$code), trying again (\$try of 2)" >&2
    sleep \$((try * 20))
    case "$n" in
        zypper) "$real" --non-interactive --gpg-auto-import-keys refresh --force >&2 || true ;;
        dnf) "$real" clean metadata >&2 || true ;;
        pacman) "$real" -Syy --noconfirm >&2 || true ;;
        apt-get) "$real" update >&2 || true ;;
    esac
done
EOF
    chmod +x "/usr/local/bin/$n"
done
hash -r 2>/dev/null || true
'

# (GITHUB_TOKEN only where a step gives it: Flamingo Files' AppImage tools
# ask GitHub's API, whose limit without one the runners share)
# (the checkout belongs to the runner's user, not root: git would refuse
# it without safe.directory, given here for any git installed later)
exec docker run --rm \
    -v "$PWD:$PWD" -w "$PWD" \
    -e CI -e GITHUB_ACTIONS -e GITHUB_WORKSPACE="$PWD" -e DEBIAN_FRONTEND=noninteractive -e GITHUB_TOKEN \
    -e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory -e GIT_CONFIG_VALUE_0='*' \
    "$image" sh -ec "$PRELUDE
$CMD"
