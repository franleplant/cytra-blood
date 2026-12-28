#!/bin/sh
# Moto, an emulator of AWS, as the bucket of `bench --s3`. It does not check signatures.
#   pip install 'moto[server,s3]'
. "$(dirname "$0")/common.sh"
create_bucket &
exec moto_server --host "${listen%:*}" --port "${listen#*:}" ${cert:+--ssl-cert "$cert" --ssl-key "$key"}
