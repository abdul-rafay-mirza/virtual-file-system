# Build stage: compile and run the tests (a failing test stops the build).
FROM gcc:13-bookworm AS build
WORKDIR /src
COPY . .
RUN make clean && make CFLAGS="-std=c11 -O2 -static" && ./test_vfs

# Runtime stage: only the static CLI. The image file lives on a volume.
FROM debian:bookworm-slim
COPY --from=build /src/vfs_cli /usr/local/bin/vfs_cli
RUN mkdir /data && chown 1000:1000 /data
USER 1000:1000
WORKDIR /data
VOLUME /data
ENTRYPOINT ["vfs_cli", "/data/disk.img"]
CMD ["ls"]
