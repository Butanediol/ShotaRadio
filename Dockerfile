# Multi-stage build for compact ShotaRadio image
# Stage 1: Builder
FROM alpine:3.19 AS builder

# Install build dependencies
RUN apk add --no-cache \
    build-base \
    cmake \
    pkgconfig \
    ffmpeg-dev \
    fftw-dev

# Set working directory
WORKDIR /build

# Copy source code
COPY . .

# Build ShotaRadio
RUN cmake -B build \
    -DCMAKE_BUILD_TYPE=Release \
    -DSHOTARADIO_BUILD_CLI=ON \
    -DSHOTARADIO_BUILD_EXAMPLES=OFF \
    -DSHOTARADIO_BUILD_TESTS=OFF \
    -DSHOTARADIO_SHARED=OFF \
    -DSHOTARADIO_STATIC=ON && \
    cmake --build build --config Release

# Stage 2: Runtime
FROM alpine:3.19

# Install runtime dependencies only
RUN apk add --no-cache \
    ffmpeg-libs \
    fftw \
    libgcc \
    libstdc++

# Copy binary from builder
COPY --from=builder /build/build/shotaradio-cli /usr/local/bin/shotaradio-cli

# Create directory for music and fonts
RUN mkdir -p /music /fonts

# Set working directory
WORKDIR /music

# Default command shows help
ENTRYPOINT ["/usr/local/bin/shotaradio-cli"]
CMD ["--help"]
