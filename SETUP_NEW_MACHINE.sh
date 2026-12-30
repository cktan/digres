#!/bin/bash
# Copyright (c) 2026 CK Tan
# SPDX-License-Identifier: MIT

# SETUP_NEW_MACHINE.sh -- take a new Ubuntu minimal machine, a gcloud VM
# for one, to a checkout of digres that is ready to build. Copy this one
# file there, and run it as yourself, not as root:
#
#   ./SETUP_NEW_MACHINE.sh
#
# 1. Install git, ssh and the tools to debug with.
# 2. Set git's name and email; it asks for them.
# 3. Make an ssh key for this machine, and print it: add it to your
#    GitHub account in a browser, on any machine. It waits for that.
# 4. Clone digres into ~/p/digres.
# 5. Run its SETUP_UBUNTU_DEV.sh: the compilers, libraries and Janet.
# 6. Install Claude Code into ~/.local/bin.
#
# Each step does nothing once its result is there, so the script can be
# run again after a failure.
set -euo pipefail

repo=git@github.com:cktan/digres.git
top=$HOME/p/digres
key=$HOME/.ssh/id_ed25519

step() { echo "== $*"; }

if [ "$(id -u)" -eq 0 ]; then
  echo "run this as yourself, not as root: it sets up your home" >&2
  exit 1
fi
# An x86-64 build uses AVX2 (arch.mk).
if [ "$(uname -m)" = x86_64 ] && ! grep -qw avx2 /proc/cpuinfo; then
  echo "this machine has no AVX2, which digres needs (BUILDING.md)" >&2
  exit 1
fi
# ext/ takes 3 GB, and the builds of the parts 4 GB.
[ "$(df --output=avail -BG "$HOME" | tail -n 1 | tr -dc 0-9)" -ge 15 ] ||
  echo "warning: less than 15 GB is free in $HOME"

# 1. The packages. A new VM may still be setting itself up, and holds
#    apt's lock while it does: wait for both.
step "apt packages"
if command -v cloud-init > /dev/null; then
  cloud-init status --wait > /dev/null || true
fi
apt=(sudo env DEBIAN_FRONTEND=noninteractive
  apt-get -o DPkg::Lock::Timeout=600)
"${apt[@]}" update
"${apt[@]}" install -y git openssh-client curl ca-certificates jq \
  gdb valgrind procps iproute2 less tmux vim

# 2. Who commits from here.
step "git"
for k in user.name user.email; do
  if ! git config --global "$k" > /dev/null; then
    read -rp "git $k: " v
    git config --global "$k" "$v"
  fi
done

# 3. The ssh key. GitHub's own host keys come from its API over HTTPS, so
#    the first connection does not have to trust what answers it.
step "ssh key for GitHub"
mkdir -p -m 700 "$HOME/.ssh"
if [ ! -f "$key" ]; then
  echo "With a passphrase, git asks for it, and Claude cannot push."
  ssh-keygen -t ed25519 -f "$key" -C "$USER@$(hostname)"
fi
if ! ssh-keygen -F github.com > /dev/null 2>&1; then
  hosts=$(curl -fsSL https://api.github.com/meta |
    jq -r '.ssh_keys[] | "github.com " + .')
  echo "$hosts" >> "$HOME/.ssh/known_hosts"
fi
# Test this machine's key alone: a key that ssh -A forwards would pass, and
# git would fail here once that connection ends.
# ssh -T exits 1 when GitHub knows the key too, as it gives no shell.
until out=$(ssh -o IdentityAgent=none -o IdentitiesOnly=yes -i "$key" \
  -T git@github.com 2>&1 < /dev/null || true)
  [[ $out == *"successfully authenticated"* ]]; do
  echo "GitHub does not take this machine's key yet: $out"
  echo "Add it at https://github.com/settings/ssh/new :"
  echo
  cat "$key.pub"
  echo
  read -rp "Press Enter when it is added: "
done

# 4. The repository.
if [ ! -d "$top/.git" ]; then
  step "clone"
  mkdir -p "$(dirname "$top")"
  git clone "$repo" "$top"
fi

# 5. What digres builds and tests with.
"$top/SETUP_UBUNTU_DEV.sh"

# 6. Claude Code, by its own installer, and its directory on PATH.
if [ ! -x "$HOME/.local/bin/claude" ]; then
  step "claude"
  curl -fsSL https://claude.ai/install.sh | bash
fi
grep -qs '\.local/bin' "$HOME/.profile" ||
  echo 'export PATH=$HOME/.local/bin:$PATH' >> "$HOME/.profile"

step "ready"
echo "Log in again, or run: . ~/.profile"
echo "Then: cd $top && DEBUG=1 make -j4 && make -j4 test"
echo "And:  claude, which asks you to log in the first time"
