#!/bin/bash
# Builds the build image and pushes it to Docker Hub. For a new image, first raise its version in
# .github/workflows/*.yml and .devcontainer/devcontainer.json, then log in with
# docker login and run this.
set -e

DOCKER_IMAGE=$(scripts/docker_image.sh)
docker build --no-cache -t "$DOCKER_IMAGE" scripts
docker push "$DOCKER_IMAGE"
