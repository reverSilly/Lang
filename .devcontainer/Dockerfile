# Reproducible CI/dev environment matching .github/workflows/ci.yaml (Ubuntu 24.04 + GCC 14 + Clang 18 + LLVM 18 + Souffle 2.5)
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        cmake \
        curl \
        git \
        ninja-build \
        pkg-config \
        python3 \
        libffi-dev \
        g++-14 \
        clang-18 \
        clang-tidy-18 \
        llvm-18-dev \
    && curl -fsSL -o /tmp/souffle.deb \
        https://github.com/souffle-lang/souffle/releases/download/2.5/x86_64-ubuntu-2404-souffle-2.5-Linux.deb \
    && apt-get install -y /tmp/souffle.deb \
    && rm -rf /tmp/souffle.deb /var/lib/apt/lists/*

WORKDIR /workspace
