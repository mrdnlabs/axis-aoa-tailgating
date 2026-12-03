ARG ARCH=armv7hf
ARG VERSION=12.10.0
ARG UBUNTU_VERSION=24.04
# Content digest of the SDK image for this ARCH (build.sh passes the pinned
# value).  A tag is mutable; the digest makes the toolchain reproducible.
ARG SDK_DIGEST

FROM axisecp/acap-native-sdk:${VERSION}-${ARCH}-ubuntu${UBUNTU_VERSION}@${SDK_DIGEST}

COPY ./app /opt/app/
WORKDIR /opt/app

# Fix permissions from Windows/WSL filesystem (777 → standard Unix)
# Required: device silently skips reverse-proxy rule creation on 777 perms.
RUN find . -type f -exec chmod 644 {} + && \
    find . -type d -exec chmod 755 {} +

RUN . /opt/axis/acapsdk/environment-setup* && acap-build ./
