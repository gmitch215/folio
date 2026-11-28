# Derived Engine Manual

The derived engine is one C daemon and its control CLI. It collects WebAssembly modules from public
sources, runs them under wasmtime, and measures how their linear memory changes between snapshots.
It stores the results as compressed shards in a Cloudflare R2 bucket, and the published run can be
read by key. The design is in [README.md](README.md). The numbers from the published run are in
[RESULTS.md](RESULTS.md).

## Host Requirements

The engine runs on Linux x86-64. The published run used paisley-park, a machine with an AMD Ryzen 9
9900X and an NVIDIA RTX 4070.

- A C17 compiler. The Makefile uses `gcc` by default and reads `CC` if it is set.
- OpenSSL development files. The Makefile finds them with `pkg-config` and falls back to `-lcrypto`.
- `curl`, `unzip`, `tar`, and `sha256sum` or `shasum`. `vendor/fetch.sh` uses them for the pinned
  sources, and uploads and fetches run `curl` as a subprocess.
- Docker. Dyn runs and adapter runs start containers on `ubuntu:24.04`. Rootless Docker works, and
  the adapter code detects it from `DOCKER_HOST`.
- wasmtime in the `.wasmtime/bin` directory of the user that runs the daemon. The daemon records its
  `--version` in the `toolchain:wasmtime` control key at start.
- Node 26. The codegen stage runs `tools/codegen.ts` under it, and the TypeScript host tools run
  under it directly. The engine looks for `node` on `PATH` unless `DERIVED_NODE` names one.
- The CUDA toolkit, only for a GPU build (`make CUDA=1`). The default GPU architecture is `sm_89`.
- Disk for the spool and the kept results. The defaults are a spool cap of 60 GiB and a fetch and dyn
  pause below 300 GiB free under the root (see [Configuration](#configuration)).

The `derived` wrapper runs the CLI on the host when the host is Linux and the root exists. Otherwise
it runs the same commands over `ssh` and `rsync` on `DERIVED_HOST`, after sourcing the remote login
profile.

## Build

Run these from the engine source directory:

```sh
vendor/fetch.sh
make
make CUDA=1 test-all
```

`vendor/fetch.sh` downloads the four pinned sources the Makefile builds, checks each archive against
its sha256, and unpacks them into `vendor/sqlite`, `vendor/zstd`, `vendor/cjson` and `vendor/yaml`. The
pins are SQLite amalgamation 3470200, zstd 1.5.6, cJSON 1.7.18 and libyaml 0.2.5. The archives are kept
in `vendor/dl/`, and the checksums are checked again on every run. Run it before the first `make`.

`make` builds `build/derived`. `make CUDA=1` adds the GPU objects from `cuda/` and links the CUDA
runtime. Without `CUDA=1`, `stubs.c` supplies the GPU entry points, and discovery runs without the
GPU. `make CUDA=1 test-all` needs the CUDA build.

The test targets are:

| Target           | What it runs                                                                                                     |
| ---------------- | ---------------------------------------------------------------------------------------------------------------- |
| `make test`      | The core suites: `db`, `ctl`, `sched`, `govern`, `util`, `safeio`, `stages`, `import`.                           |
| `make test-all`  | Every `tests/*/test_*.c` against the objects that exist. `test_screen` needs `CUDA=1` and is skipped without it. |
| `make asan`      | The core suites built with AddressSanitizer and UndefinedBehaviorSanitizer.                                      |
| `make test-slow` | The end-to-end daemon script, `tests/e2e_daemon.sh`.                                                             |

Every test binary is run with the `NOR2` environment (no Cloudflare variables). `TEST_PREFIX` sets the
scratch root the tests write into. The default is `build/prefix`. `tests/e2e_pipeline.sh` runs the
first end-to-end pass in a temporary root. It needs `DERIVED_BIN` and `E2E_BASE` set.

The `derived build` wrapper command runs `make -j4` at low priority in the root's engine directory. It
adds `CUDA=1` when `nvcc` is installed in its standard location.

The source is split by concern:

| Directory         | Contents                                                                                                                               |
| ----------------- | -------------------------------------------------------------------------------------------------------------------------------------- |
| `src/core/`       | The database, logging, safe file I/O, shards and packs, codecs, utilities and the shared engine header.                                |
| `src/pipeline/`   | The queued stages (resolve, fetch, extract, static, store, codegen, dyn, price, m13, adapt, upload) and the import and generator code. |
| `src/scheduling/` | The scheduler, the governor and the daemon loop.                                                                                       |
| `src/control/`    | The `derived` command line (`ctl.c`), the report builder and the entry point.                                                          |
| `src/discovery/`  | The GPU search, the pools, the laboratory, analysis and the M13 simulator.                                                             |
| `src/research/`   | The p4 research tools.                                                                                                                 |

`tests/` mirrors that layout, with one directory per source directory. Shared headers and test shims
are in `tests/support/`. `tests/fixtures/io/make.py` is Python. It generates the byte-exact archive
fixtures, and the gate does not run it.

The host tools in `tools/` are TypeScript and run under Node 26:

- `census.ts` summarizes an engine database (see [Reading the Published Run](#reading-the-published-run)).
- `codegen.ts` is the V8 code-size probe that the codegen stage runs.
- `pack_raw.ts` inflates every member of a PHP module pack into a raw file and an index.
- `packstrings_summary.ts` summarizes the output of `p4 packstrings`.
- `p4zend_ops.ts` writes `src/research/p4zend_ops.h` from the PHP 8.5.12 opcode sources.

`tests/e2e_query.ts` is the query helper that the end-to-end scripts use. It reads the status JSON on
standard input and runs read-only queries against `state/engine.db`, through `node:sqlite`.

## Root Layout

`DERIVED_ROOT` is required and has no default. The engine creates the directories below at start, and
it refuses the filesystem root. Any other directory works.

| Path                                        | Holds                                                                                                                                                                                 |
| ------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `engine/`                                   | The synced source, copied by `derived sync`. `engine/build/derived` is the binary. `engine/tools/` holds the TypeScript host tools, and the codegen stage reads its probe from there. |
| `state/engine.db`                           | The SQLite database, in WAL mode. It is the whole state: sources, items, binaries, jobs, snapshots, shards, the control table and the discovery and analysis records.                 |
| `state/daemon.pid`                          | The pidfile. The daemon holds an exclusive `flock` on it, so a second daemon refuses to start.                                                                                        |
| `spool/fetch/`                              | Downloaded artifacts, until extraction finishes.                                                                                                                                      |
| `spool/bin/`                                | Extracted modules, named by sha256.                                                                                                                                                   |
| `spool/snap/`                               | Coredumps from dyn runs, per run.                                                                                                                                                     |
| `spool/out/`                                | Manifests, reports and archive copies waiting for upload.                                                                                                                             |
| `spool/tmp/`                                | Scratch space for archive extraction, and cached resolve responses.                                                                                                                   |
| `keep/rows/`, `keep/samples/`, `keep/ref/`  | Priced page rows, discovery samples and reference data. The reaper never touches `keep/`.                                                                                             |
| `keep/import/<label>/`                      | Modules imported with `import` or `gen-synthetic`.                                                                                                                                    |
| `keep/discovery/`, `keep/lab/`              | Discovery checkpoints, epoch records, candidate lists and laboratory runs.                                                                                                            |
| `keep/adapt/`, `keep/hydrate/`, `keep/m13/` | Adapter manifests and kept logs, hydrate status and logs, and M13 counters and profiles.                                                                                              |
| `keep/catalog.json`                         | The verified predictor catalog.                                                                                                                                                       |
| `logs/engine.log`, `logs/reap.log`          | The daemon log and the reaper log. Each rotates at 32 MiB.                                                                                                                            |
| `reports/`                                  | Status snapshots, analysis JSON, the interim report, checkpoint files and reap plans.                                                                                                 |
| `ctl/flags.txt`                             | A mirror of the pause keys and the stop flag, rewritten every heartbeat.                                                                                                              |
| `adapters/`, `adapters-data/`, `runtimes/`  | Adapter definitions and their data, and the runtime files the adapter sandbox mounts read-only.                                                                                       |

The `$DERIVED_ROOT` variable is used for every path in this manual.

## Configuration

### Environment Variables

| Variable                          | Read by                                      | Meaning                                                                                                                                                                |
| --------------------------------- | -------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `DERIVED_ROOT`                    | Every command                                | The root directory. Required, with no default. The binary and the wrapper stop with an error when it is unset.                                                         |
| `DERIVED_HOST`                    | The `derived` wrapper and `launch-engine.sh` | The ssh host for a remote run. The wrapper reads it only when the command runs on another machine. `launch-engine.sh` requires it.                                     |
| `DERIVED_NET_LOCK`                | Fetch, the net governor, the hydrate scripts | The box-wide lock directory for downloads over 100 MB. Default `/tmp/derived-net.lock`. A host shared with other projects sets it to the lock path those projects use. |
| `DERIVED_NODE`                    | The codegen stage                            | The Node 26 binary. Without it, the engine searches `PATH`.                                                                                                            |
| `DERIVED_MEM_CAP_G`               | `launch-engine.sh`                           | The memory cap in GiB the launch script assumes for the daemon. The `systemd-run` scope it starts allows 1 GiB more. Default 7.                                        |
| `DM_GPU_MEM_CAP`                  | Discovery                                    | The GPU memory cap for the search, in bytes.                                                                                                                           |
| `DOCKER_HOST`                     | Adapter runs                                 | When it points at a rootless Docker socket, adapter containers skip the user mapping.                                                                                  |
| `CLOUDFLARE_ACCOUNT_ID`           | R2                                           | The account identifier. The R2 endpoint is built from it at runtime, and it is never written to a file.                                                                |
| `CLOUDFLARE_R2_KEY_ID`            | R2                                           | The R2 access key identifier.                                                                                                                                          |
| `CLOUDFLARE_R2_SECRET_ACCESS_KEY` | R2                                           | The R2 secret. The engine passes it to `curl` on standard input, so it does not appear in the process list.                                                            |

The net lock is a directory. The fetch stage creates it for the duration of a transfer over 100 MB,
and removes it afterwards. The net governor pauses big fetches while another project holds it.

The engine refuses to upload when any of the three R2 variables is missing. The upload job then waits
300 seconds and does not count an attempt. The `r2:status` control key records the reason.

The bucket is `folio`, and every key begins with `derived/v1/`. Both are fixed in the source.

### Settings

Settings live in the `control` table. `derived set key=value` validates a value against its row below
and then stores it. The daemon reads the table on every tick, so a change takes effect without a
restart. `derived get` lists every setting. It marks a value as changed when it differs from the
default.

Sizes accept a number with an optional `K`, `M`, `G` or `T` suffix, in binary units. A `B` or `iB` tail
is allowed. Ranges below are the limits the code enforces.

| Setting               | Default                                                   | Range                              | Meaning                                                                                                                                                            |
| --------------------- | --------------------------------------------------------- | ---------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `cpu_slots`           | 8                                                         | 1 to 64                            | Worker threads for the CPU stages. A dyn run also holds one.                                                                                                       |
| `fetch_parallel`      | 3                                                         | 1 to 16                            | Concurrent `curl` processes for fetch.                                                                                                                             |
| `net_rate`            | 4M                                                        | 1 KiB to 1 TiB                     | Global fetch rate cap in bytes per second.                                                                                                                         |
| `dyn_parallel`        | 2                                                         | 0 to 16                            | Concurrent dyn containers. 0 turns dyn off.                                                                                                                        |
| `adapt_parallel`      | 1                                                         | 0 to 8                             | Concurrent adapter runs.                                                                                                                                           |
| `upload_parallel`     | 4                                                         | 1 to 32                            | Upload threads.                                                                                                                                                    |
| `m13_parallel`        | 1                                                         | 1 to 32                            | Concurrent M13 jobs.                                                                                                                                               |
| `starve_ms`           | 60000                                                     | 0 to 86400000                      | A stage that has waited this long for a slot takes the next free slot.                                                                                             |
| `mem_cap`             | 7G                                                        | 64 MiB to 1 TiB                    | Daemon resident memory. Above it, new work pauses until memory is 1 GiB lower.                                                                                     |
| `spool_cap`           | 60G                                                       | 1 MiB to 1 PiB                     | Spool size. Fetch and dyn claims stop at 90 percent of it.                                                                                                         |
| `min_free_root`       | 300G                                                      | 0 to 1 PiB                         | Free space on the filesystem that holds the root. Fetch and dyn pause below it.                                                                                    |
| `min_free_sys`        | 30G                                                       | 0 to 1 PiB                         | Free space on the system filesystem. Fetch and dyn pause below it.                                                                                                 |
| `min_free_mem`        | 4G                                                        | 0 to 1 PiB                         | Available memory from `/proc/meminfo`. Dyn and CPU stages pause below it.                                                                                          |
| `pack_level`          | 15                                                        | 1 to 19                            | zstd level for bin and snap packs.                                                                                                                                 |
| `pack_target`         | 512M                                                      | 1 MiB to 4 GiB                     | Compressed size at which a pack seals.                                                                                                                             |
| `pack_age`            | 3600                                                      | 1 to 86400                         | Seconds after which an open pack seals.                                                                                                                            |
| `shard_target`        | 64M                                                       | 64 KiB to 2 GiB                    | Size at which a shard seals.                                                                                                                                       |
| `shard_age`           | 300                                                       | 1 to 86400                         | Seconds after which an open shard seals.                                                                                                                           |
| `codegen_quota`       | 6000                                                      | 0 to 1000000                       | Total codegen jobs the engine enqueues.                                                                                                                            |
| `analysis_every`      | 7200                                                      | 60 to 604800                       | Seconds between analysis runs. An analysis also runs after 500 new snapshots.                                                                                      |
| `sample_threshold`    | 2048                                                      | 0 to 4100                          | A priced page whose best base-family cost exceeds this many bytes is offered to the discovery sample pool.                                                         |
| `sample_cap`          | 600000                                                    | 0 to 100000000                     | Capacity of the discovery sample pool. 0 turns sampling off.                                                                                                       |
| `gpu`                 | on                                                        | on, off                            | Discovery on the GPU.                                                                                                                                              |
| `lab`                 | on                                                        | on, off                            | The synthetic memory laboratory, which runs for 1200 seconds every 6 hours on the GPU thread.                                                                      |
| `disc_share_residual` | 50                                                        | 0 to 100                           | Share of GPU time for the residual search.                                                                                                                         |
| `disc_share_access`   | 30                                                        | 0 to 100                           | Share of GPU time for the access search.                                                                                                                           |
| `disc_share_mutation` | 20                                                        | 0 to 100                           | Share of GPU time for the mutation search.                                                                                                                         |
| `stages`              | all                                                       | `all` or a list of stage names     | The stages the scheduler may claim. Listing `store` also enables `snappack`.                                                                                       |
| `reap_mode`           | dry                                                       | off, dry, on                       | Spool deletion. `dry` logs what it would delete and changes nothing.                                                                                               |
| `max_attempts`        | 5                                                         | 1 to 100                           | Attempts before a job becomes `failed`.                                                                                                                            |
| `dyn_inputs`          | noargs,help,version,stdin-text,stdin-bin                  | list                               | The inputs each dyn run receives.                                                                                                                                  |
| `family_cap`          | 40                                                        | 1 to 100000                        | Binaries per family that dyn and price process.                                                                                                                    |
| `tier_max`            | 1                                                         | 1 to 3                             | The highest source tier that resolve processes.                                                                                                                    |
| `fetch_first`         | wasmer,vmware-wasi-runtimes,emscripten-forge              | source IDs, or `none`              | Sources whose items fetch first.                                                                                                                                   |
| `load_cap`            | 16                                                        | 1 to 1024                          | Load average minus the daemon's own threads. Above it, CPU and dyn work pause.                                                                                     |
| `net_trip`            | 3M                                                        | 1 KiB to 1 TiB                     | Other traffic on the default interface, in bytes per second, that pauses fetch after 10 seconds.                                                                   |
| `gpu_other_cap`       | 2G                                                        | 0 to 1 TiB                         | GPU memory used by other processes. Above it, discovery pauses.                                                                                                    |
| `temp_trip`           | 96                                                        | 0 to 105                           | CPU temperature in degrees Celsius. CPU, dyn and GPU work pause when it holds for 30 seconds, and resume 10 degrees lower. 0 turns it off.                         |
| `night`               | on                                                        | on, off                            | The night profile switch.                                                                                                                                          |
| `night_window`        | 23:00-07:00                                               | `HH:MM-HH:MM`                      | The local hours of the night profile.                                                                                                                              |
| `night_tz`            | America/Chicago                                           | a zone under `/usr/share/zoneinfo` | The time zone for the window. The value is checked against the zone database at `set` time.                                                                        |
| `night_profile`       | cpu_slots=12,fetch_parallel=8,dyn_parallel=6,net_rate=12M | `key=value` list                   | Overrides that apply inside the window. Allowed keys: `cpu_slots`, `fetch_parallel`, `dyn_parallel`, `upload_parallel`, `net_rate`, `net_trip`, `load_cap`, `gpu`. |
| `q2_fuel`             | 16777216                                                  | 1 to 2^62                          | Fuel threshold for the split inside Q2.                                                                                                                            |
| `q3_fuel`             | 67108864                                                  | 1 to 2^62                          | Fuel a workload needs for Q3.                                                                                                                                      |
| `q2_pages`            | 16                                                        | 0 to 2^32                          | Changed-page threshold for the split inside Q2, and for the Q4 check on adapter runs.                                                                              |
| `q3_pages`            | 256                                                       | 0 to 2^32                          | Changed pages that Q3 needs.                                                                                                                                       |

The day profile is the table above as set. Between the ends of `night_window`, the keys in
`night_profile` take their night values. `derived night skip` keeps the day profile until the window
ends, and `derived night resume` undoes a skip.

Each `derived set` call validates its value before it writes. A failed check prints the reason and
leaves the table unchanged.

### Launch Options

`deploy/launch-engine.sh` prints a plan and changes nothing unless `--go` is given. It requires
`DERIVED_ROOT` and `DERIVED_HOST`. Its flags map onto settings and commands.

| Flag            | Effect                                                                                                          |
| --------------- | --------------------------------------------------------------------------------------------------------------- |
| `--go`          | Sync, build, run `selftest`, set the flags below, add a corpus and a run label if given, then start the daemon. |
| `--corpus FILE` | A corpus YAML under the `corpus/` directory of the engine source. It is added with `corpus add`.                |
| `--threads N`   | Sets `cpu_slots`.                                                                                               |
| `--net-rate R`  | Sets `net_rate`, for example `4M` or `800K`.                                                                    |
| `--no-gpu`      | Sets `gpu off`.                                                                                                 |
| `--no-dyn`      | Sets `dyn_parallel 0`.                                                                                          |
| `--reap`        | Sets `reap_mode on`. The default is `dry`.                                                                      |
| `--run-label L` | Creates a run with `new-run --label L`.                                                                         |

The preflight checks free space (300 GB on the root's filesystem and 30 GB on the system filesystem),
Node 26, the GPU, the wasmtime binary, the R2 variables and the net lock directory. In unit mode it
checks that the root's ACL grants the service user access, and it skips the checks that only the service
user can run. It refuses to start when a preflight check fails or when the unit is already active.

The script starts the daemon in one of three ways, chosen by what the host has. The systemd unit comes
first when one exists. With `--go` the script then prints the `sudo systemctl start` command for an
operator to run, and it starts nothing. Otherwise it uses a `systemd-run --user` scope with a memory cap
and a CPU quota, or `setsid nohup` with no cap. The scope and plain paths wait up to 30 seconds for a
heartbeat. The script takes the engine source from the directory above `deploy/` and syncs it to
`$DERIVED_ROOT/engine/` on the host.

For unit mode, `DERIVED_UNIT_USER` names the service user and `DERIVED_UNIT_WASMTIME` names its wasmtime
binary, so the preflight can check them. Both are optional.

## Running

### Deploy Templates

The production run uses a systemd unit. The templates and setup scripts live in `deploy/`:

| File                                        | Use                                                                                                                                                                                                                                                                                |
| ------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `deploy/paisley-setup.sh`                   | One-time host setup, run as the login user with sudo. It creates the service user, rootless Docker for that user, the directory for the environment file, and a copy of wasmtime in the service user's state directory. It fills in the unit template and calls `paisley-node.sh`. |
| `deploy/paisley-node.sh`                    | Copies Node 26.10.0 from nvm into the service user's state directory, and writes the `DERIVED_NODE` drop-in.                                                                                                                                                                       |
| `deploy/paisley-r2-env.sh`                  | Copies the three R2 variables from the login shell into the environment file, with mode 640. It prints each name and whether it is set, and never the value.                                                                                                                       |
| `deploy/derived-engine.service`             | The unit template. The setup replaces its placeholders and installs the result under `/etc/systemd/system`.                                                                                                                                                                        |
| `deploy/derived-engine.service.d/node.conf` | The drop-in template that sets `DERIVED_NODE`.                                                                                                                                                                                                                                     |
| `deploy/launch-engine.sh`                   | Preflight and launch, described under [Launch Options](#launch-options).                                                                                                                                                                                                           |

The setup reads four variables. `DERIVED_ROOT` is the engine root. `DERIVED_UNIT_USER` is the service
user to create. `DERIVED_STATE_DIR` is that user's home, which holds the wasmtime and Node copies.
`DERIVED_ENV_FILE` is the environment file the unit reads. `paisley-node.sh` needs `DERIVED_UNIT_USER`
and `DERIVED_STATE_DIR`. `paisley-r2-env.sh` needs `DERIVED_UNIT_USER` and `DERIVED_ENV_FILE`.

The order is: run `paisley-setup.sh`, then run `paisley-r2-env.sh` with the three R2 variables set in
the login shell, then start the unit. The setup also caps the service user's systemd slice at 300
percent CPU and 4 GiB of memory, which covers rootless Docker and the dyn containers.

The unit template takes these placeholders, which the setup fills with `sed`: `@DERIVED_ROOT@`,
`@DERIVED_UID@`, `@DERIVED_USER@`, `@DERIVED_STATE_DIR@` and `@DERIVED_ENV_FILE@`. The filled unit
has these settings:

| Directive                                         | Value                                            | Purpose                                                 |
| ------------------------------------------------- | ------------------------------------------------ | ------------------------------------------------------- |
| `User`, `Group`                                   | the service user                                 | The daemon never runs as an operator account.           |
| `ExecStart`                                       | `@DERIVED_ROOT@/engine/build/derived daemon`     | The daemon.                                             |
| `WorkingDirectory`, `DERIVED_ROOT`                | the root                                         | The root the daemon manages.                            |
| `DOCKER_HOST`                                     | the service user's rootless socket               | Dyn and adapter containers run in that Docker instance. |
| `EnvironmentFile`                                 | a root-owned file, readable by the service group | The three R2 variables.                                 |
| `DERIVED_NODE`                                    | a drop-in with the Node 26 binary                | The codegen stage.                                      |
| `Nice`, `IOSchedulingClass`, `CPUWeight`          | 19, idle, 10                                     | Lowest priority against other work on the host.         |
| `CPUQuota`, `MemoryHigh`, `MemoryMax`, `TasksMax` | 800%, 7G, 8G, 1024                               | Limits for the whole daemon and its children.           |
| `ReadWritePaths`                                  | the root, `/tmp` and the state directory         | The only paths the daemon can write.                    |
| `ProtectSystem`, `NoNewPrivileges`                | strict, yes                                      | Read-only system, no privilege gain.                    |
| `Restart`, `RestartSec`                           | on-failure, 60                                   | Restart on non-zero exit, after a minute.               |

The setup installs the unit without enabling or starting it. An operator starts it with
`sudo systemctl start derived-engine`, and runs `sudo systemctl enable derived-engine` if the daemon
should start at boot. The `derived` CLI never calls `sudo`.

`systemctl` limits set with `set-property` are kept as drop-ins and override the template. Check the
live values with `systemctl cat derived-engine` after any change.

After editing the unit, run `sudo systemctl daemon-reload`.

### Foreground Runs

Run the daemon in a terminal for debugging:

```sh
export DERIVED_ROOT
"$DERIVED_ROOT/engine/build/derived" daemon --foreground
```

The `--foreground` flag also writes log lines to standard error. Without it, the daemon writes only
to `logs/engine.log`. Only one daemon can hold the root. A second start prints the pid of the first
and exits.

### The derived Wrapper

`derived` is a shell wrapper in the source tree, with these commands:

| Command         | Effect                                                                                                   |
| --------------- | -------------------------------------------------------------------------------------------------------- |
| `derived sync`  | Copies the source to `$DERIVED_ROOT/engine/`, excluding `build/`, `vendor/dl/` and `corpus/validation/`. |
| `derived build` | Runs `make -j4` in the root's engine directory, at low priority.                                         |
| `derived top`   | Runs `top` over a terminal, so the screen and `ctrl-c` work over `ssh`.                                  |
| `derived help`  | Prints the wrapper header and the binary's usage text.                                                   |
| anything else   | Passes the arguments to the binary on the host, or over `ssh` to `DERIVED_HOST`.                         |

The wrapper stops with an error when `DERIVED_ROOT` is unset. It needs `DERIVED_HOST` only for a
command that runs on another machine. Run `vendor/fetch.sh` in the source tree before the first
`derived build`, because `derived sync` copies the vendored sources but not their downloads.

## The Pipeline

Items and jobs move through `pending`, `running` and `done`, or to `failed` or `discarded`. A lease
on a running row lasts 600 seconds. If the lease lapses, or the daemon starts, the row returns to
`pending`. A failed attempt waits 60 seconds times two to the power of the attempt count, capped at
6 hours. After `max_attempts` attempts, the row becomes `failed` and keeps its last error.

A `discarded` row is a rejection the engine makes on purpose. The reason is stored in `error`, and no
attempt is counted. Examples are an artifact over `max_bytes`, a refused download (HTTP 403, 404 or
410), an archive over the extraction cap, a module that a dyn mode cannot start, and an adapter run
that exits with status 4, which means the workload does not apply. `failed` is for errors that a fix
or a retry can change.

| Stage                       | Reads                                             | Writes                                                                                                                                                                                       | Failure                                                                                                                                                                                                                                               |
| --------------------------- | ------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `resolve`                   | A source from the corpus, through its listing API | Items (URL and expected size)                                                                                                                                                                | `failed` on a bad source spec or a failed item write.                                                                                                                                                                                                 |
| `fetch`                     | An item URL                                       | An artifact in `spool/fetch/`, with its sha256. Uses `curl --fail --location --max-filesize --retry` and resumes with `-C -`. Artifacts over 100 MB take the net lock.                       | `failed` after retries. `discarded` for over `max_bytes` or a refusal.                                                                                                                                                                                |
| `extract`                   | An artifact                                       | Binaries in `spool/bin/`, named by sha256. Recognizes raw modules, zip, tar, tgz, tar.xz, wheel, vsix, crx and conda archives, and base64 modules in text. Duplicates by sha256 are skipped. | `failed` for an unreadable archive. `discarded` for the extraction cap or a bomb guard.                                                                                                                                                               |
| `static`                    | A binary                                          | One static record per binary in `static/` shards, plus the family signature and the instantiate-image rows.                                                                                  | A malformed module is recorded with its parse error. It is not dropped.                                                                                                                                                                               |
| `store`                     | A binary                                          | Appended to the open bin pack, one zstd frame per binary.                                                                                                                                    | `failed` on a write error.                                                                                                                                                                                                                            |
| `codegen`                   | A sampled binary                                  | A V8 code-size record in `codegen/` shards, from `tools/codegen.ts` under Node 26. The probe has a 60-second timeout, a 16 GiB address-space limit and a 64 KiB output cap.                  | `failed` on timeout or a bad probe output.                                                                                                                                                                                                            |
| `hydrate`                   | An adapter that sets `hydrate` to `true`          | A pinned clone and an install step. Status and logs go to `keep/hydrate/<id>`.                                                                                                               | A failed step discards the adapter's pending `adapt` jobs, with the step name as the reason. A later success brings them back. The hydrate job is `discarded` for a repository that is gone or a module that cannot be built, and `failed` otherwise. |
| `adapt`                     | An adapter and a size                             | A sandbox run. The manifest and boundary images go to `spool/out/`, and the run is ingested as a snapshot chain at ladder 5.                                                                 | `failed` on timeout or a non-zero exit. `discarded` for exit status 4. The timeout is `est_s` times 4 plus 30 seconds, capped at 1800.                                                                                                                |
| `dyn`                       | A WASI command or a self-contained module         | `runs_dyn` rows and coredumps in `spool/snap/<run>/`, with a `dyn` shard. Runs the fuel ladder, the growth ladder and a determinism replay.                                                  | `failed` when wasmtime or Docker cannot start (Docker exit 125 to 127). A guest trap is a result, not a failure.                                                                                                                                      |
| `profile`                   | A binary with a dyn run                           | An access profile in `m13-profile/` shards.                                                                                                                                                  | `failed` when no dyn run exists.                                                                                                                                                                                                                      |
| `price`                     | A snapshot, its parent and its module image       | Page rows in `keep/rows/`, per-snapshot statistics and discovery samples.                                                                                                                    | `failed` when the snapshot or its parent is missing or outside the root, or when a row buffer cannot be written.                                                                                                                                      |
| `snappack`                  | A coredump of a priced snapshot                   | A snap pack with an index, in the run's `snap/` directory.                                                                                                                                   | `failed` on a read or write error.                                                                                                                                                                                                                    |
| `m13`                       | A priced snapshot                                 | Direct-access plan rows in the `m13/` shard. Synthetic snapshots are skipped.                                                                                                                | `failed` when the snapshot is missing or outside the root.                                                                                                                                                                                            |
| `alloc`                     | A priced snapshot with statistics                 | Allocator records. Instantiate images and synthetic snapshots are skipped.                                                                                                                   | `failed` when the snapshot has no statistics.                                                                                                                                                                                                         |
| `upload`                    | A sealed shard                                    | An R2 object (single PUT or multipart), verified with a HEAD. The shard becomes `uploaded`.                                                                                                  | `failed` after retries. A missing credential releases the job for 300 seconds.                                                                                                                                                                        |
| `discovery` (periodic, GPU) | The sample pool and train batches                 | Checkpoints and epoch records in `keep/discovery/`, candidate lists, and `keep/catalog.json` after verification.                                                                             | Runs on its own thread, not in the job queue. Pauses on the `gpu` setting and the GPU governor.                                                                                                                                                       |
| `analysis` (periodic, CPU)  | Rows and statistics                               | Regime ladders, the selector, catalog curves and the interim report. Writes `analysis_runs` and `reports/analysis-<utc>.json`.                                                               | Pauses with the CPU governor.                                                                                                                                                                                                                         |
| `reap` (periodic)           | Spool files with a verified upload                | Unlinks each verified file through one deletion path. Writes a plan under `reports/` before it acts, and logs each decision to `logs/reap.log`.                                              | Refuses any path that fails a check. The refusal is logged.                                                                                                                                                                                           |

The `stages` setting filters the queued stages, and `upload` is one of them. `reap`, `discovery` and
`analysis` run on their own timers, and `stages` does not affect them.

### Quality Levels

Each workload gets a quality level `q`, which the analysis uses to pick populations.

| Level | Meaning                                                                                                                        |
| ----- | ------------------------------------------------------------------------------------------------------------------------------ |
| 0     | Static record only.                                                                                                            |
| 1     | Instantiate image only, with no snapshot.                                                                                      |
| 2     | Below Q3. `q2_fuel` and `q2_pages` split this level.                                                                           |
| 3     | At least `q3_fuel` fuel and `q3_pages` changed pages, measured against the instantiate image on the last fuel-ladder snapshot. |
| 4     | Adapter workloads whose recomputed correctness check passes and that change enough pages (`q2_pages`).                         |
| 5     | Imported chains.                                                                                                               |

`derived requalify` recomputes every level from the stored fields.

## Commands

Every command below is a subcommand of the binary. The wrapper passes it through unchanged.

### Status and Top

| Command                          | Effect                                                                                                                                                                                                       |
| -------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `status [--json]`                | Daemon state, run, stage counts and rates, ETA per finite stage, governor trips, discovery epoch, disk and spool, and R2 totals. `--json` prints the status as a JSON object, which includes an `alive` key. |
| `top [--every S] [--count N]`    | The status view, redrawn every `S` seconds (default 1). It runs on the alternate screen and scrolls. Without a terminal, it prints `N` frames, or runs until `ctrl-c` when `N` is 0 (the default).           |
| `progress`                       | One line per stage: done over total, failures, rate per hour and ETA.                                                                                                                                        |
| `report [--full] [--frozen]`     | The interim interpretation of the data so far. `--full` adds every section. `--frozen` reads the frozen test split, which discovery never reads.                                                             |
| `tail [N]`                       | The last `N` lines of `logs/engine.log`. The default is 40.                                                                                                                                                  |
| `errors [--stage S] [--limit N]` | The most common failure messages, grouped by stage. The default limit is 25.                                                                                                                                 |

The keys in `top` are `j` or the down arrow to scroll one line, `k` or the up arrow to scroll back,
space or PageDown to move one page down, `b` or PageUp to move one page up, `g` to go to the top,
`G` to go to the bottom, `q` to quit, and `ctrl-c` to quit.

### Control

| Command                                 | Effect                                                                                                                                                                                                                                                                                           |
| --------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `pause [stage...]`                      | Pauses the named stages, or every stage when none is named.                                                                                                                                                                                                                                      |
| `resume [stage...]`                     | Resumes the named stages, or every stage when none is named.                                                                                                                                                                                                                                     |
| `stop [--now]`                          | Graceful stop. The daemon claims no new work, waits up to 45 seconds for jobs in flight, seals and uploads open shards within its budget, and exits. The command waits up to 1200 seconds. `--now` kills subprocesses and exits. Leases recover at the next start. The command waits 30 seconds. |
| `restart`                               | Requests a graceful stop with the restart flag. The daemon exits with status 75, and systemd starts it again after `RestartSec`. The command waits up to 300 seconds for the new pid.                                                                                                            |
| `set key=value ...`                     | Changes one or more settings (see [Settings](#settings)).                                                                                                                                                                                                                                        |
| `get [key]`                             | Prints one setting, or all of them.                                                                                                                                                                                                                                                              |
| `night [status\|skip\|resume\|on\|off]` | Shows the night profile. `skip` keeps the day profile until the current window ends. `resume` cancels a skip. `on` and `off` set the `night` setting.                                                                                                                                            |
| `requalify`                             | Recomputes the quality level of every run and binary, and prints the counts per level.                                                                                                                                                                                                           |
| `repair-parents [--go]`                 | Relinks snapshots whose parent row is missing, and discards price and snappack jobs for snapshots that never existed. Dry run without `--go`.                                                                                                                                                    |
| `checkpoint [--hours H]`                | Writes the checkpoint report for `H` whole hours of uptime, and freezes the catalog and selector for that checkpoint. Without `--hours`, it uses the current uptime.                                                                                                                             |
| `selftest`                              | Runs the built-in checks: the parsers on fixtures, the coder round trip, the CPU and GPU score parity, and the deletion refusals.                                                                                                                                                                |
| `daemon [--foreground]`                 | Runs the daemon.                                                                                                                                                                                                                                                                                 |

### Data and Imports

| Command                                                                                                  | Effect                                                                                                                                                                                                                                        |
| -------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `corpus add <yaml>`                                                                                      | Adds a corpus file. Sources are matched by ID. New sources are appended, and changed sources are resolved again. The file is copied into the database and uploaded.                                                                           |
| `corpus check <yaml>`                                                                                    | Resolves each source with its listing API and prints the item and expected-binary counts. It downloads no artifacts.                                                                                                                          |
| `corpus list`                                                                                            | Lists the sources with their status and counts.                                                                                                                                                                                               |
| `corpus disable <id>`                                                                                    | Stops a source and marks its pending items `discarded`.                                                                                                                                                                                       |
| `import <dir>`                                                                                           | Copies the `.wasm` files in a directory into `keep/import/<label>/`, and adds them as a `local` source in the validation group. Files that lack the `\0asm` header are skipped.                                                               |
| `import-snapshots <dir> --label L [--module <wasm>] [--group train\|validation] [--here]`                | Imports the snapshot files in a directory under a label. The request waits in the control table for the daemon's import thread. `--here` runs it in the calling process instead.                                                              |
| `retag-snapshots <label\|prefix*>` or `retag-snapshots --list <file> --group train\|validation [--here]` | Moves imported snapshots between the validation group and the training captures, by label, by label prefix, or by a list of snapshot paths. Price runs again for the moved snapshots. A move to validation drops their pool samples.          |
| `gen-synthetic <n> [--seed S] [--label L]`                                                               | Writes `n` seeded synthetic modules (1 to 10000) into `keep/import/<label>/`, and adds a local source in the synthetic domain. The ground truth goes to `keep/synthetic/truth/`. The default seed is 1, and the default label is `synthetic`. |
| `retry [--stage S] [--source ID] [--sha SHA] [--error TEXT] [--ref N]`                                   | Moves matching `failed` rows back to `pending` and resets their attempts.                                                                                                                                                                     |
| `discard [--source ID] [--sha SHA] [--stage S]`                                                          | Marks matching `pending` or `failed` rows `discarded`. It needs at least one filter and deletes no data.                                                                                                                                      |
| `reprocess --stage S [--source ID] [--sha SHA] [--error TEXT] [--ref N]`                                 | Requeues a stage for `done`, `failed` or `discarded` rows. For `dyn`, it also clears runs that have no snapshot, so they run again. Binaries missing from the spool are fetched back from their R2 pack.                                      |
| `alloc backfill [--per-family N]`                                                                        | Enqueues allocator jobs for snapshots priced before the stage existed. The default `N` is 3. `N` of 0 means every snapshot.                                                                                                                   |
| `m13 backfill [--q N] [--init] [--go]`                                                                   | Enqueues M13 jobs for priced snapshots without one, at quality `N` or higher (default 0). `--init` includes instantiate images. Dry run without `--go`.                                                                                       |
| `m13 profile [--q N] [--per-family K] [--go]`                                                            | Enqueues access-profile jobs for the top `K` binaries per family at quality `N` or higher. The defaults are `N` 3 and `K` 1. Dry run without `--go`.                                                                                          |
| `m13 simulate <workload> [--classes F --report F] [--base-ns NS]`                                        | Simulates the access cost of one workload.                                                                                                                                                                                                    |
| `m13 simulate all --report F`                                                                            | Simulates every workload and writes one report.                                                                                                                                                                                               |

### Reports and Archive

| Command                             | Effect                                                                                                                                                                                                                                                                                                                                     |
| ----------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `m13 report [--out FILE]`           | Writes the M13 report now, to `reports/m13-<utc>.json` by default.                                                                                                                                                                                                                                                                         |
| `archive [--label L]`               | Seals and uploads everything for the current run. It writes the status, the interim report, the analysis and a database copy to `reports/<utc>/` and to the upload queue. In the database copy, every text value has the root path replaced with `$DERIVED_ROOT` before upload. It marks the run archived when the last shard is uploaded. |
| `new-run --label L [--corpus file]` | Starts a new run. The binary store is shared across runs. `--corpus` adds a corpus file to the new run.                                                                                                                                                                                                                                    |
| `reap [--dry-run]`                  | Runs one reap pass. It still obeys `reap_mode`. `--dry-run` prints the plan.                                                                                                                                                                                                                                                               |

### Pools and Adapters

| Command                                                   | Effect                                                                                                                                               |
| --------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------- |
| `pools build [--pool access\|mutation\|q4\|all] [--here]` | Builds the discovery pools. With a daemon running, it queues the request for the daemon. `--here` builds in the calling process. Default pool `all`. |
| `pools status`                                            | Prints each pool's summary and its last epoch, read from its files under `keep/discovery/`.                                                          |
| `adapt sync`                                              | Loads `adapters/*/adapter.json` into the registry and enqueues their jobs.                                                                           |
| `adapt list`                                              | Lists adapters by priority, with job, done, failed and Q4 counts.                                                                                    |
| `adapt ingest <dir>`                                      | Ingests an adapter output made outside the daemon. The directory is copied into the spool first when it lies elsewhere.                              |

### The p4 Research Tools

These commands read chain directories or memory images and write JSON. They do not change the
database.

| Command          | Usage                                                                                                                                                                                               |
| ---------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `p4 ladder`      | `p4 ladder <chain-dir>... --module <wasm> --out <json>`                                                                                                                                             |
| `p4 packstrings` | `p4 packstrings <pack-dir> <chain-dir>... --module <wasm> --out <json>`                                                                                                                             |
| `p4 provenance`  | `p4 provenance <image.mem>... --module <wasm> --pack <dir> --train <image.mem>... --out <json> [--base]`                                                                                            |
| `p4 zendcensus`  | `p4 zendcensus <chain-dir>... --module <wasm> --out <json> [--unsigned] [--live]`, or `p4 zendcensus <image.mem>... --rank-unknown --module <wasm> --out <json> --txt <file> [--top-per-image <k>]` |
| `p4 fields`      | `p4 fields <chain-dir\|image.mem>... --module <wasm> --out <json> [--dict-from <train-list>]`                                                                                                       |
| `p4 extent`      | `p4 extent <chain-dir>... --out <json> --summary <txt> --recipes <json> --batch <list> [--exclude <dir/stem>]...`                                                                                   |
| `p4 d13`         | `p4 d13 <chain-dir>... --module <wasm> --out <json>`                                                                                                                                                |

`p4 provenance` takes the held-out images as its positional arguments. `--train` names the training
images of the same site. `--base` adds `base_recomputed` to each row, which is the zstd level 1 size of
a rebuilt buffer.

`p4 extent` and `p4 d13` are dispatched by the CLI but do not appear in its usage text. Their own
usage messages are the reference above.

### R2

| Command    | Effect                                                                                                                                                                                           |
| ---------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `r2 check` | Checks that the credentials are present, without printing them. It then writes a probe object under `derived/v1/_probe/` and reads it back with a HEAD. The probe is a real write to the bucket. |

## Adapters

An adapter is a directory under `adapters/` that runs one workload in the sandbox and reports what it
measured. The daemon discovers adapters from their `adapter.json` files. It syncs them when a file
changes, at most once a minute.

The directory name is the adapter ID. The shared harnesses live under `adapters/lib-hosts/` (`js`,
`lua`, `php` and `py`). Run scripts call TypeScript harnesses directly under Node 26. An example run
script is a shell file that execs `node` on a `.ts` harness. Workerd modules stay `.js`.

The adapter tools live under `adapters/tools/`:

- `check_manifest.ts` checks an output directory against the contract. With `--adapters` it also
  recomputes the correctness check the way the engine does.
- `sandbox.sh` runs one adapter size exactly as the adapt stage does.
- `hydrate.sh` runs the install step for an adapter that needs one. It reads `DERIVED_NET_LOCK`.
- `browser.sh` runs a browser adapter in the browser image with no network.

### adapter.json

| Field              | Required      | Meaning                                                                                                                                                                              |
| ------------------ | ------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| `id`               | yes           | Must equal the directory name. Letters, digits, `.`, `_` and `-`, up to 64 characters.                                                                                               |
| `sizes`            | yes           | An object with any of the keys `s`, `m` and `l`. Each size has `est_s` (seconds) and `est_mb` (megabytes). The smallest size sets the priority, and every size sets its run timeout. |
| `runner`           | no            | `sandbox` is the default. Any other value registers the adapter with no jobs, and its results are ingested with `adapt ingest`.                                                      |
| `hydrate`          | no            | `true` runs `adapters/tools/hydrate.sh` once for the adapter before its `adapt` jobs.                                                                                                |
| `profile`          | no            | `true` instruments the smallest size. `"all"` instruments every size. A profile needs `module.sha256`, and the module must already be in the corpus.                                 |
| `module.sha256`    | for `profile` | The sha256 of the module, as 64 lowercase hex characters.                                                                                                                            |
| `expected_q`       | no            | The expected quality level, from 0 to 4. It adds to the adapter's priority.                                                                                                          |
| `domain`, `family` | no            | Used for the research priority. A domain with fewer than five workload families at Q4 gets a higher priority, and so does a family with no correct run.                              |

The priority is `(4D + 3F + Q + A) / (T + 0.1 S)`. `D` is 1 for a domain with fewer than five Q4
workload families. `F` is 1 for a family with no correct run. `Q` is `expected_q` divided by 4. `A`
is 1 when `profile` is set. `T` and `S` are the `est_s` and `est_mb` of the smallest size.

### Manifest

The run script writes `manifest.json` in its output directory. The engine ingests the manifest and the
files it names. Required keys:

| Key                                   | Rule                                                                                                                                                                                                                                                                                                             |
| ------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `version`                             | `1` or `2`.                                                                                                                                                                                                                                                                                                      |
| `adapter`, `size`, `family`, `domain` | Strings. `size` is `s`, `m` or `l`.                                                                                                                                                                                                                                                                              |
| `provenance`                          | One of `corpus`, `npm`, `pyodide`, `source-built`, `benchmark` or `production`.                                                                                                                                                                                                                                  |
| `host`                                | An object with a `name`.                                                                                                                                                                                                                                                                                         |
| `correctness`                         | An object with a boolean `ok` and a `check` description. `compare` is `sha256`, `numeric-tolerance`, `structural`, or absent for a self-comparison. `sha256` and `numeric-tolerance` need `output` (a file in the output directory) and `golden` (a path inside the adapter directory). `tolerance` is a number. |
| `metrics`                             | An object.                                                                                                                                                                                                                                                                                                       |
| `boundaries`                          | 1 to 64 entries. Each has a `name` (letters, digits, `.`, `_` and `-`, up to 48 characters), a strictly increasing integer `seq`, and files.                                                                                                                                                                     |

Version 1 names one module with `module_sha256`, and each boundary has a `file` that ends in `.mem`.
An optional `profile` object names a counters file and a boundary `seq`, and it may set `nsites`.

Version 2 declares `modules` (1 to 16 entries, each with `id`, `sha256` and an optional `role`) and
`memories` (1 to 8 entries, each with `id`, `module`, `kind` of `guest`, `counters` or `scaffold`,
`index` and `shared`). At least one memory must be `guest`. Each boundary's `files` object is keyed by
memory ID. Guest files are `.mem` images from 1 byte to 1 GiB, inside the output directory and without
symlinks.

### Sandbox

Each adapter run starts `docker run` with `--network none`, a read-only root, a 1 GiB `/tmp`, a 1 GiB
executable `/work`, 4 GiB of memory, 2 CPUs, 256 processes, `--security-opt no-new-privileges` and
`--cap-drop ALL`. Unless Docker is rootless, the container runs as the daemon's user and group. The
adapter directory, the adapter data and the runtime files are mounted read-only. The output directory
is mounted at `/out`.

The run script receives `FOLIO_SIZE` and `FOLIO_OUT=/out`. When a profile is set, it also receives
`FOLIO_PROFILE_MODULE`, which points at the instrumented module. A run that exits with status 4 means
the workload does not apply, and the job is discarded. A run past its timeout is killed, and its log
is kept under `keep/adapt/failed/`.

### Adding a Workload

1. Create `adapters/<id>/` with `adapter.json`, an executable `run` script and any golden file the
   check needs.
2. Run `adapters/tools/sandbox.sh <id> <s|m|l> <out-dir>` for each size, and check each output
   directory with `node adapters/tools/check_manifest.ts <out-dir>`.
3. Run `derived adapt sync`. The daemon also syncs when the file changes.
4. Check the queue with `derived adapt list`.

## R2 and the Public Bucket

### Upload Rules

Uploads use `curl --aws-sigv4 aws:amz:auto:s3` with the credentials on standard input, and each object
carries a `Content-MD5` header and `x-amz-meta-*` labels for the schema, engine version, run, row count
and kind.

Objects up to 64 MiB go up in one PUT. Larger objects go up as a multipart upload with 32 MiB parts.
Each part carries its own `Content-MD5` and gets up to four tries. A failure after the upload is created
aborts it. The object's metadata records the MD5 of the whole file under `content-md5`.

Verification compares the HEAD response with the local file. For a single PUT, the ETag must equal the
local MD5. A multipart ETag is not an MD5, so only the size is compared.

### Key Layout

Every key begins with `derived/v1/`.

| Key                                                               | Contents                                                                                                                                       |
| ----------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------- |
| `README.md`                                                       | The layout and schema, uploaded once per schema version.                                                                                       |
| `bin/pack-NNNNNN.zst` and `bin/pack-NNNNNN.idx.tsv.zst`           | Binary packs. Each binary is an independent zstd frame. The index lists sha256, offset, compressed length, length, first source and toolchain. |
| `runs/<run>/corpus/<id>.<sha8>.yaml`                              | Corpus files as added.                                                                                                                         |
| `runs/<run>/static/shard-NNNNNN.ndjson.zst`                       | Static records, one per binary.                                                                                                                |
| `runs/<run>/codegen/shard-NNNNNN.ndjson.zst`                      | Code-size records.                                                                                                                             |
| `runs/<run>/dyn/shard-NNNNNN.ndjson.zst`                          | One record per dyn run.                                                                                                                        |
| `runs/<run>/snap/pack-NNNNNN.zst` and `.idx.tsv.zst`              | Coredumps, one frame each.                                                                                                                     |
| `runs/<run>/rows/shard-NNNNNN.tsv.zst`                            | Priced page rows. The first line names the columns.                                                                                            |
| `runs/<run>/rows-validation/`, `rows-synthetic/`, `rows-capture/` | The same row format, for validation modules, generated modules and captured snapshots.                                                         |
| `runs/<run>/m13/shard-NNNNNN.tsv.zst`                             | Direct-access plans, one line per priced page.                                                                                                 |
| `runs/<run>/m13-profile/shard-NNNNNN.ndjson.zst`                  | Access profiles, one per profiled binary.                                                                                                      |
| `runs/<run>/samples/pack-NNNNNN.zst`                              | Discovery samples.                                                                                                                             |
| `runs/<run>/reports/<utc>/`                                       | `status.json`, `interim.md` and `analysis.json`, from `archive`.                                                                               |
| `runs/<run>/checkpoints/<h>h/`                                    | The checkpoint report and the frozen catalog and selector.                                                                                     |
| `runs/<run>/state/engine-<utc>.db.zst`                            | A database copy, from `archive`. The root path in its text values is `$DERIVED_ROOT`.                                                          |
| `manifests/<run>/<kind>-NNNNNN.json`                              | Per-object metadata: sha256, size, counts, schema version and engine version.                                                                  |

The `<utc>` in a name is a UTC timestamp in the form `20261128T210000Z`. A shard name uses six digits.
A shard's uploaded key is the one the `shards` table stores.

### Reading the Published Run

The published run is readable at `https://folio-derived.gmitch215.dev/`. Keys are used verbatim. For
example, this key returns HTTP 200:

```sh
curl -I https://folio-derived.gmitch215.dev/derived/v1/runs/1/m13/shard-000547.tsv.zst
```

The root URL returns 404 because the bucket does not list its objects. The published database copy is
`derived/v1/runs/1/state/engine-20261128T214254Z.db.zst`, 209 MB. Download it, decompress it, and
summarize it with the census tool:

```sh
curl -O https://folio-derived.gmitch215.dev/derived/v1/runs/1/state/engine-20261128T214254Z.db.zst
zstd -d engine-20261128T214254Z.db.zst -o engine.db
node tools/census.ts engine.db
```

`node tools/census.ts <engine.db> [--json]` prints the run, input, source, item, binary, snapshot, job,
discovery, storage and analysis sections as Markdown. `--json` prints the same sections as JSON. The
counts in [RESULTS.md](RESULTS.md) come from this tool.

To find keys in a local root, read the `shards` table, which holds the keys of the shards and the
archived files. Manifests are recorded in `spool_files`:

```sh
sqlite3 "$DERIVED_ROOT/state/engine.db" "SELECT kind, r2_key FROM shards WHERE status = 'uploaded' ORDER BY id LIMIT 20"
```

```sh
sqlite3 "$DERIVED_ROOT/state/engine.db" "SELECT r2_key FROM spool_files WHERE uploaded = 1 AND r2_key LIKE 'derived/v1/manifests/%' LIMIT 20"
```

The `archive` command writes the database copy under `runs/<run>/state/`, and its name carries the
archive time.

## Operating

### Governors

The governor checks the system every 2 seconds. A trip pauses the stages it names and records its reason
in the `gov:trips` control key, which `status` prints.

| Trip        | Setting                                                                      | Pauses                                                         | Clears                                                                                            |
| ----------- | ---------------------------------------------------------------------------- | -------------------------------------------------------------- | ------------------------------------------------------------------------------------------------- |
| `free-root` | `min_free_root`                                                              | Fetch, dyn                                                     | Free space is back above the floor.                                                               |
| `free-sys`  | `min_free_sys`                                                               | Fetch, dyn                                                     | Free space is back above the floor.                                                               |
| `spool`     | `spool_cap`                                                                  | Fetch, dyn. Reaping runs every 60 seconds while it is tripped. | Spool is below 90 percent of the cap.                                                             |
| `load`      | `load_cap`                                                                   | CPU and dyn                                                    | Load minus own threads is at or below the cap.                                                    |
| `net`       | `net_trip`                                                                   | Fetch                                                          | Other traffic stays under the trip for 60 seconds. Traffic over the trip for 10 seconds trips it. |
| `netlock`   | the net lock directory (`DERIVED_NET_LOCK`, default `/tmp/derived-net.lock`) | Fetches over 100 MB                                            | The lock directory is gone.                                                                       |
| `free-mem`  | `min_free_mem`                                                               | CPU and dyn                                                    | Available memory is back above the floor.                                                         |
| `mem`       | `mem_cap`                                                                    | Fetch, dyn, CPU and GPU                                        | Daemon memory is 1 GiB below the cap.                                                             |
| `temp`      | `temp_trip`                                                                  | CPU, dyn and GPU                                               | Temperature is 10 degrees below the trip.                                                         |
| `gpu`       | `gpu_other_cap`                                                              | Discovery                                                      | Other GPU memory use is at or below the cap.                                                      |

### Stopping

`derived stop` asks the daemon to finish. The daemon claims no new work, waits up to 45 seconds for
jobs in flight, ends their subprocesses if they are still running, seals and uploads open shards within
its budget, and exits. The budget is 80 seconds, inside the unit's default stop timeout of 90 seconds.

`derived stop --now` kills subprocesses at once. Leases then recover when the daemon starts again.

### Restarting on a New Build

```sh
derived build
derived restart
```

`restart` sets the restart flag and stops the daemon with status 75. systemd restarts the unit after
`RestartSec`, which is 60 seconds in the template, and the new binary runs. A plain `stop` followed by
`sudo systemctl start` does the same thing, with the operator in the loop.

### Archiving a Run

```sh
derived archive --label <label>
derived new-run --label <next-label>
```

`archive` seals every open shard and queues the reports and the database copy. The database copy has
the root path rewritten to `$DERIVED_ROOT` in its text values, so it does not carry the host's path.
The run is marked archived once every one of its shards is uploaded. Starting a new run with `new-run`
keeps the binary store and the database.

### Reaping

`reap_mode` sets what the reaper does. `off` never deletes. `dry` writes the plan and logs what it would
delete. `on` deletes, one file at a time.

The reaper deletes a spool file only when all of these hold: the path is under the spool, the file is a
regular file owned by the engine's user on the same device, it has a row in `spool_files` with a verified
upload, and its R2 object passed verification. It refuses paths with `..`, relative paths, glob
characters, and paths that resolve to a directory or a link. It also refuses the filesystem root and
paths under the home directory of the user that runs the daemon. It deletes nothing under `keep/`. Each
decision is logged to `logs/reap.log`.

```sh
derived reap --dry-run
```

A pass writes its plan under `reports/` before it acts. A dry run keeps a dated file,
`reports/reap-plan-<utc>.tsv`. Daemon passes overwrite `reports/reap-plan-latest.tsv`, because the log
already names every unlink and refusal.

### Night Profile

The night profile applies the overrides in `night_profile` between the ends of `night_window`, in
`night_tz`. Use `derived night status` to see whether the profile is active and when it changes next.
Use `derived night skip` to keep the day values until the current window ends.

### Logs

The daemon writes `logs/engine.log`, and the reaper writes `logs/reap.log`. Each rotates at 32 MiB and
keeps two older files, `.1` and `.2`. Use `derived tail` and `derived errors` before reading the files
directly.
