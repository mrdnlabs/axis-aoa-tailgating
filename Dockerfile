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

# Signing identity from build.sh (.env.signing); empty = keep the placeholders.
ARG SIGN_VENDOR=""
ARG SIGN_VENDOR_ID=""
RUN if [ -n "$SIGN_VENDOR_ID" ]; then \
        sed -i -E \
            -e "s/(\"vendor\": *\")[^\"]*/\1$SIGN_VENDOR/" \
            -e "s/(\"vendorId\": *\")[^\"]*/\1$SIGN_VENDOR_ID/" manifest.json && \
        grep -q "\"vendorId\": \"$SIGN_VENDOR_ID\"" manifest.json; \
    fi

RUN . /opt/axis/acapsdk/environment-setup* && acap-build ./
