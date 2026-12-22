#!/bin/sh
# ML-DSA with OpenSSL 3.5+, pure, empty context; the key pair is derived from a 32-byte seed.
#   mldsa.sh public-key <44|65|87> <seed hex>   DER SubjectPublicKeyInfo on stdout
#   mldsa.sh sign       <44|65|87> <seed hex>   message on stdin, signature on stdout
set -eu

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
openssl genpkey -algorithm "ML-DSA-$2" -pkeyopt "hexseed:$3" -out "$work/key.pem"

case $1 in
    public-key) openssl pkey -in "$work/key.pem" -pubout -outform DER ;;
    sign)
        # pkeyutl signs a raw message only from a regular file.
        cat > "$work/message"
        openssl pkeyutl -sign -inkey "$work/key.pem" -rawin -in "$work/message"
        ;;
    *) echo "unknown command: $1" >&2; exit 2 ;;
esac
