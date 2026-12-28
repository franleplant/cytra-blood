# Reads the arguments of `local_s3`, which `bench` passes to every S3 server.
data= listen= bucket= cert= key=
while [ $# -gt 0 ]; do
    case $1 in
        --data) data=$2; shift ;;
        --listen) listen=$2; shift ;;
        --bucket) bucket=$2; shift ;;
        --cert) cert=$2; shift ;;
        --key) key=$2; shift ;;
        --delay-ms) [ "$2" = 0 ] || { echo "$0 has no --delay-ms" >&2; exit 2; }; shift ;;
        --memory | --log) ;;
        *) echo "$0: unknown argument $1" >&2; exit 2 ;;
    esac
    shift
done

# Runs beside the server, which has no buckets at first.
create_bucket() {
    if [ -n "$cert" ]; then url=https://$listen; else url=http://$listen; fi
    for _ in $(seq 100); do
        curl -sf -o "$data.created" --noproxy 127.0.0.1 ${cert:+--cacert "$SSL_CERT_FILE"} --user "$AWS_ACCESS_KEY_ID:$AWS_SECRET_ACCESS_KEY" \
            --aws-sigv4 aws:amz:us-east-1:s3 -X PUT "$url/$bucket" && return
        sleep 0.1
    done
    echo "$0: cannot create the bucket $bucket" >&2
}
