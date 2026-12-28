# cytra-blood

Durable actors on nothing but an S3 bucket, written in [Blood](https://github.com/anomalyco/blood),
for actors written in Blood. It is a rewrite of [Cytra](https://github.com/franleplant/cytra), a
Rust port of the ideas of celld and workerd. There is no Rust in it: the node, the actor SDK, the
local S3 server, the examples and the test harness are all Blood.

Every actor is a SQLite database. Nodes share only the bucket: a conditional write gives one node
the ownership of an actor under a fencing epoch, and a write is acknowledged once its pages are in
the bucket and the ownership record has been read again. When a node dies, another takes its actors
over from the bucket.

This is an experiment on a pre-alpha language, not something to run a business on. See
[what is missing](#what-is-missing) and [how it compares with the Rust version](docs/comparison.md).

## Try it

You need Blood 0.0.25 (it breaks with every release, so the version matters) and clang 16 or later.

```sh
blood build cytra_node.main --release -o bin/cytra
blood build local_s3.main --release -o bin/local_s3
blood build counter.main --release -o bin/counter

export CYTRA_BUCKET=s3://demo CYTRA_ENDPOINT=http://127.0.0.1:9000
export AWS_ACCESS_KEY_ID=local AWS_SECRET_ACCESS_KEY=local
bin/local_s3 --data .local-s3 --listen 127.0.0.1:9000 --bucket demo &
bin/cytra deploy examples/counter
bin/cytra node --node-id n1 --data-dir .cytra/n1 --listen 127.0.0.1:8080 --internal-listen 127.0.0.1:8081 &

curl -XPOST localhost:8080/counter/a/inc        # 1
curl -XPOST localhost:8080/counter/a/inc        # 2
curl localhost:8080/total/a,b                   # actors calling actors
```

Start a second node with another `--node-id`, data directory and ports, kill the first with
`kill -9`, and go on counting. The new owner waits out the lease of the dead one:
`CYTRA_TTL_MS`, 10 seconds by default.

### On a real bucket

```sh
export CYTRA_BUCKET=s3://my-bucket CYTRA_REGION=eu-west-1
export AWS_ACCESS_KEY_ID=... AWS_SECRET_ACCESS_KEY=...   # and AWS_SESSION_TOKEN, if you have one
```

Without `CYTRA_ENDPOINT` the bucket is at Amazon S3 in that region. For another provider set it to
`https://host[:port]`; the bucket goes in the path. The provider must support conditional writes
(`If-Match` and `If-None-Match`). Certificates are checked against the system's authorities, or
against those in the PEM file that `SSL_CERT_FILE` names. The same goes for what actors fetch.

Two warnings. TLS comes from Blood's own `pkg/tls`, which its authors call early and unaudited. And
only the connection to the bucket and outbound fetches use it: the public port and the traffic
between nodes are plain HTTP, so put the first behind a proxy and keep the second on a private
network.

## Writing actors

An application is an ordinary Blood program. It gets events and answers them; the SDK
(the package `cytra`, in `sdk/`) gives it storage, SQL, alarms, WebSockets, queues, workflows, KV,
D1, R2 and calls to other actors.

```blood
fn Counter.fetch(mut c: Counter, req: cytra.Request) -> cytra.Response needs { cytra.Host } fails { cytra.Error } {
    let n = (cytra.storage.get_json<i64>("n")? ?? 0) + 1
    cytra.storage.put_json("n", n)?
    cytra.Response.text("$n")
}
```

An event is a transaction: if the handler fails, its writes are gone. `cytra.json` lists the
bindings, in the format of the Rust version.

| Example | Shows |
|---|---|
| [counter](examples/counter/counter.blood) | storage, SQL, alarms, KV, R2, calls between actors, re-entrancy, cron triggers |
| [chat](examples/chat/chat.blood) | hibernatable WebSockets with tags and attachments |
| [assets-d1](examples/assets-d1/assets_d1.blood) | static assets with `_headers` and `_redirects`, a D1 database with migrations |
| [queues-workflows](examples/queues-workflows/queues_workflows.blood) | queues with batches, retries and dead letters; workflows with steps, sleeps and events |

They have the routes of the examples of the same name in the Rust version.

## How it works

- **The application is a separate native process.** The Rust version runs WebAssembly in wasmtime,
  which is Rust, so it could not stay. The node talks to the program over a Unix socket, one
  connection per event that runs. This isolates crashes, not hostile code: run only programs that
  you trust.
- **One thread per connection.** Blood has blocking sockets and threads, and that is all this uses.
- **Its own segment format.** After each commit the node reads the changed pages from the SQLite
  WAL and uploads them, LZ4-compressed, as `cells/<cell>/e<epoch>/s<to>-<from>`. Commits that arrive
  during an upload go out together in the next. A snapshot replaces every 256 segments.
- **SQLite is Blood's own port,** `bsqlite`. It has no recursive CTEs, `RIGHT` or `FULL` joins, or
  virtual tables other than FTS5 and JSON.

| Directory | Holds |
|---|---|
| `node/` | the node: ownership, replication, alarms, queues, workflows, D1, assets, WebSockets |
| `sdk/` | the actor SDK and the protocol between node and program |
| `web/` | a small HTTP/1.1 server and client |
| `s3/` | `local_s3`, an S3 server for local use |
| `bench/` | the checks and measurements, which run either version |

## Checks

```sh
for p in queues_workflows assets_d1 chat bench; do blood build $p.main --release -o bin/$p; done
bin/bench check
bin/bench check tls    # https, with good and bad certificates; needs the openssl program
```

This starts fleets of one to three nodes and tests them from outside, with `kill -9` and paused
nodes under load. The same checks run on the Rust version; see [the comparison](docs/comparison.md).

## What is missing

Compared with the Rust version:

- **Acknowledgement from other nodes' disks** (the "fleet proof"). Here every write waits for the
  bucket.
- TLS 1.2: `https://` works only with servers that speak TLS 1.3, as Amazon S3 does.
- Retrying when the bucket answers "slow down": the request that needed it fails.
- Streamed request and response bodies: bodies are buffered, up to 64 MiB.
- WebSocket connections that an actor opens itself.
- Restoring a large actor page by page: here an actor is downloaded whole before its first event.
- Spreading and rebalancing actors by load: an actor lives where it was first used.
- Cron expressions with seconds: here they have five fields.
- A time limit for a single SQL statement, and renewing the lease of a queue batch while a slow
  handler runs.
- Giving actors up on `SIGTERM`: other nodes wait for the lease to run out.
- `cytra dev`, `cytra diagnose`, and the commands for R2 and D1. D1 migrations run by themselves
  when a database is first used after a deployment.
- The TLA+ specifications, the simulator and the fuzzers. The protocol here is a simpler relative of
  the verified one and has only the checks above behind it.

A bucket written by one version cannot be read by the other.
