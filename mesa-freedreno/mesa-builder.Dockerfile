ARG BASE_IMAGE=qnx65-armv7-toolchain:latest
FROM --platform=linux/amd64 ${BASE_IMAGE}

USER root
RUN apt-get update && \
    DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      bison flex g++ pkg-config \
      python3-mako python3-yaml python3-packaging && \
    rm -rf /var/lib/apt/lists/*

