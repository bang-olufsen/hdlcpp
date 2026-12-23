#!/bin/bash
# Prints the build image used by CI, scripts/docker_shell.sh and the devcontainer
set -e

grep -m1 "image:" .github/workflows/build.yml | xargs | cut -d ' ' -f2
