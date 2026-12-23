FROM ubuntu:24.04

ENV USER=user

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
    build-essential \
    ca-certificates \
    ccache \
    clang-18 \
    cmake \
    file \
    gdb \
    git \
    lcov \
    libboost-dev \
    libclang-rt-18-dev \
    locales \
    python3 \
    python3-dev \
    sudo \
    && apt-get clean \
    && rm -rf /var/lib/apt/lists/*

# The ubuntu image has a user with UID 1000 already: rename it, so files written to mounted
# folders belong to the host user (usually UID 1000 too)
RUN usermod -l $USER -d /home/$USER -m ubuntu \
    && groupmod -n $USER ubuntu \
    && echo "$USER ALL=(root) NOPASSWD:ALL" > /etc/sudoers.d/$USER \
    && chmod 0440 /etc/sudoers.d/$USER

RUN locale-gen en_US.UTF-8
