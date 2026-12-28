#!/bin/sh
# MinIO as the bucket of `bench --s3`. It checks signatures and conditions on writes.
#   go install github.com/minio/minio@latest
. "$(dirname "$0")/common.sh"
[ -z "$cert" ] || { mkdir -p "$data/certs"; cp "$cert" "$data/certs/public.crt"; cp "$key" "$data/certs/private.key"; }
mkdir -p "$data/certs" "$data/objects"
create_bucket &
export MINIO_ROOT_USER="$AWS_ACCESS_KEY_ID" MINIO_ROOT_PASSWORD="$AWS_SECRET_ACCESS_KEY" MINIO_BROWSER=off
exec minio server --quiet --certs-dir "$data/certs" --address "$listen" "$data/objects"
