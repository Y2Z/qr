FROM alpine:3.22 AS builder

RUN apk add --no-cache \
        build-base \
        zlib-dev \
        zlib-static

WORKDIR /src
COPY Makefile config.mk qr.c ./

RUN make LDFLAGS="-static -s"

FROM scratch
COPY --from=builder /src/qr /usr/local/bin/qr
ENTRYPOINT ["/usr/local/bin/qr"]
