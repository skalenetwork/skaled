FROM alpine:3.22
RUN apk add --no-cache openssl
COPY mldsa.sh /usr/local/bin/mldsa.sh
ENTRYPOINT ["mldsa.sh"]
