#!/bin/bash
# Install Ubuntu CI packages for the static bundle build and tests.
set -eu
packages=(
	build-essential autoconf automake libtool make pkg-config
	curl ca-certificates git
	cmake bzip2 libssl-dev
)
sudo apt-get update
sudo apt-get install -y "${packages[@]}"
