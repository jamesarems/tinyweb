# syntax=docker/dockerfile:1

# ---- build: musl toolchain, thrown away afterwards -------------------
FROM alpine:3.20 AS build
RUN apk add --no-cache gcc musl-dev make
WORKDIR /src
COPY tinyweb.c Makefile ./
RUN make static

# ---- run: nothing but the binary ------------------------------------
FROM scratch

COPY --from=build /src/tinyweb /tinyweb
COPY www/ /var/www/
COPY conf/tinyweb.conf /etc/tinyweb/tinyweb.conf

USER 65534:65534
EXPOSE 8080

HEALTHCHECK --interval=30s --timeout=3s --start-period=2s --retries=3 \
    CMD ["/tinyweb", "--healthcheck", "/etc/tinyweb/tinyweb.conf"]

ENTRYPOINT ["/tinyweb"]
CMD ["/etc/tinyweb/tinyweb.conf"]
