# cytra-blood

Durable actors on nothing but an S3 bucket, written in [Blood](https://github.com/anomalyco/blood),
for actors written in Blood. It is a rewrite of [Cytra](https://github.com/franleplant/cytra), a
Rust port of the ideas of celld and workerd. There is no Rust in it: the node, the actor SDK, the
local S3 server, the examples and the test harness are Blood. The one part in C is the core of the
sandbox (`node/sandbox/`), in which every actor runs as WebAssembly, cut off from the machine and from
the other actors.

Every actor is a SQLite database. Nodes share only the bucket: a conditional write gives one node
the ownership of an actor under a fencing epoch, and a write is acknowledged once its pages are in
the bucket and the ownership record has been read again. When a node dies, another takes its actors
over from the bucket.

This is an experiment on a pre-alpha language, not something to run a business on. See
[what is missing](#what-is-missing) and [how it compares with the Rust version](docs/comparison.md).

## Try it

You need Blood 0.0.25 (it breaks with every release, so the version matters), clang 16 or later with
`wasm-ld`, and, where you run `cytra deploy`, clang and `wasm2c` 1.0.34 from
[wabt](https://github.com/WebAssembly/wabt/releases/tag/1.0.34) (`apt install wabt` on Ubuntu 24.04).
Nodes need none of these. All of this was tested on Linux only.

```sh
sh vendor/fetch.sh    # Blood's SQL engine with a patch; needs git
blood build cytra_node.main --release -o bin/cytra
blood build local_s3.main --release -o bin/local_s3
BLOOD_CPU=-mno-simd128 blood build counter.event --release --target wasm32-unknown-unknown --emit cdylib -o bin/counter.wasm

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

Actors can fetch from public addresses only. `CYTRA_FETCH_PRIVATE=1` lets them reach the machine
itself and private networks too, for local use or when you trust the application.

Two warnings. TLS comes from Blood's own `pkg/tls`, which its authors call early and unaudited. And
only the connection to the bucket and outbound fetches use it: the public port and the traffic
between nodes are plain HTTP, so put the first behind a proxy and keep the second on a private
network.

## Writing actors

An application is a Blood program, built as a WebAssembly module. It gets events and answers them; the SDK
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

- **Every actor has a sandbox.** The Rust version runs WebAssembly in wasmtime, which is Rust, so it
  could not stay. Here `wasm2c` turns the module into C whose memory accesses and indirect calls cannot
  leave the module, and clang compiles that. See [the sandbox](#the-sandbox).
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
| `vendor/` | the patch that gives Blood's SQL engine a time limit |
| `bench/` | the checks and measurements, which run either version |

## The sandbox

`cytra deploy` translates the module and uploads the result. Each node runs it in a second process,
which gets none of the node's environment and talks to it over a Unix socket. In that process every
resident actor has an instance of the module to itself. A request, a cron trigger, a queue batch and a
workflow run each see a new one.

- An instance has its own memory, at most 128 MiB. It cannot reach any other, nor make a system call.
  Its only way out is the host calls that the SDK makes, and the node checks and answers those.
- An event may run for 30 seconds (`CYTRA_EVENT_TIMEOUT_MS`), calls included. Its SQL is stopped after
  nine tenths of that, and the event gets an error. A statement that is cut short changes nothing.
  D1 databases give each call, migrations included, the same time.
- An instance that crashes or runs for too long is dropped, and its event fails. The other actors
  notice nothing.
- `fetch` does not reach private addresses: the machine itself, private networks, or the address where
  clouds keep credentials. The node checks the address that it connects to, not the name.
- Behind this is a second wall, for a fault in wasm2c, clang or `node/sandbox/` that lets an actor out.
  [A system call filter](node/sandbox/jail.c) (seccomp) leaves the process only what it needs to
  compute and to talk to the node. It cannot open a file or a socket, start a program, touch another
  process, or make memory runnable. Linux only, on x86-64 and arm64; the second is untested.

`bench check sandbox` deploys [a hostile application](bench/hostile/hostile.c) that tries to break these
rules, and runs [native code](bench/hostile/escape.c) behind the second wall. What the sandbox does not
do:

- The second wall protects the machine, not the actors from each other: one that got out of its
  instance could read the memory of the others in the process and make host calls as them.
- Nobody has audited how these parts are put together, and a fault in the kernel or in the node's
  handling of host calls is outside both walls.
- `cytra deploy` reads the module with wasm2c and clang, on the machine where you run it. For a
  stranger's module, run it in a container.
- SQL runs in the node. Until its time is up a statement can use a whole CPU, and up to 128 MiB of
  memory for its results.
- All actors of a deployment share its KV, D1 and R2 bindings and may call each other.

## Checks

```sh
for p in counter chat assets_d1 queues_workflows; do
  BLOOD_CPU=-mno-simd128 blood build $p.event --release --target wasm32-unknown-unknown --emit cdylib -o bin/$p.wasm
done
blood build bench.main --release -o bin/bench
bin/bench check
bin/bench check tls    # https, with good and bad certificates; needs the openssl program
bin/bench check --s3-slow-down 5    # the bucket refuses one request in five, as S3 does when busy

# The same with the bucket in somebody else's server
go install github.com/minio/minio@latest && bin/bench check --tls --s3 bench/emulators/minio.sh
pip install 'moto[server,s3]' && bin/bench check --tls --s3 bench/emulators/moto.sh
```

This starts fleets of one to three nodes and tests them from outside, with `kill -9` and paused
nodes under load. The same checks run on the Rust version; see [the comparison](docs/comparison.md).

[Moto](https://github.com/getmoto/moto) emulates AWS but accepts any signature;
[MinIO](https://github.com/minio/minio) checks them. All suites pass on both. Amazon S3 itself has
only been asked for its certificate and for the answer to a wrong key.

## What is missing

Compared with the Rust version:

- **Acknowledgement from other nodes' disks** (the "fleet proof"). Here every write waits for the
  bucket.
- TLS 1.2: `https://` works only with servers that speak TLS 1.3, as Amazon S3 does.
- Streamed request and response bodies: bodies are buffered, up to 64 MiB.
- WebSocket connections that an actor opens itself.
- Restoring a large actor page by page: here an actor is downloaded whole before its first event.
- Spreading and rebalancing actors by load: an actor lives where it was first used.
- Cron expressions with seconds: here they have five fields.
- Renewing the lease of a queue batch while a slow handler runs.
- Giving actors up on `SIGTERM`: other nodes wait for the lease to run out.
- `cytra dev`, `cytra diagnose`, and the commands for R2 and D1. D1 migrations run by themselves
  when a database is first used after a deployment.
- The TLA+ specifications, the simulator and the fuzzers. The protocol here is a simpler relative of
  the verified one and has only the checks above behind it.

A bucket written by one version cannot be read by the other.
