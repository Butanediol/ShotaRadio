# Multi-stage build for compact ShotaRadio image
# Stage 1: Builder
FROM alpine:3.19 AS builder

# Install build dependencies
RUN apk add --no-cache \
    build-base \
    cmake \
    pkgconfig \
    ffmpeg-dev \
    fftw-dev \
    curl-dev \
    freetype-dev \
    fontconfig-dev \
    bzip2-dev \
    expat-dev

# Set working directory
WORKDIR /build

# Copy source code
COPY . .

# Build ShotaRadio
RUN cmake -B build \
    -DCMAKE_BUILD_TYPE=Release \
    -DSHOTARADIO_BUILD_CLI=ON \
    -DSHOTARADIO_BUILD_EXAMPLES=OFF && \
    cmake --build build --config Release

# Stage 2: Runtime
FROM alpine:3.19

# Install runtime dependencies only
RUN apk add --no-cache \
    ffmpeg-libs \
    fftw \
    libcurl \
    libgcc \
    libstdc++ \
    font-dejavu \
    font-noto-cjk \
    font-noto-emoji

# Copy binary from builder (statically linked with libshotaradio)
COPY --from=builder /build/build/shotaradio-cli /usr/local/bin/shotaradio-cli

# Create directory for music
RUN mkdir -p /music

# Set working directory
WORKDIR /music

# Default command shows help
ENTRYPOINT ["/usr/local/bin/shotaradio-cli"]
CMD ["--help"]
