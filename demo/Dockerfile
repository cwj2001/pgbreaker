FROM postgres:16-alpine AS builder

RUN apk add --no-cache build-base

WORKDIR /build
COPY Makefile pgbreaker.control ./
COPY sql ./sql
COPY src ./src

RUN make with_llvm=no && make with_llvm=no install

FROM postgres:16-alpine

COPY --from=builder /usr/local/lib/postgresql/pgbreaker.so /usr/local/lib/postgresql/
COPY --from=builder /usr/local/share/postgresql/extension/pgbreaker.control /usr/local/share/postgresql/extension/
COPY --from=builder /usr/local/share/postgresql/extension/pgbreaker--0.1.0.sql /usr/local/share/postgresql/extension/
COPY demo/init.sql /docker-entrypoint-initdb.d/01-init.sql
