# nix-ci-eval

A small, fast, parallel discoverer of a flake's buildable outputs for one
system.

It discovers the following outputs, scoped to a given system:

- `packages`
- `checks`
- `devShells`
- `formatter`
- `devShell`

and streams newline-delimited JSON, one object per discovered output:

```console
$ nix run github:NorfairKing/nix-ci-eval -- --flake github:NorfairKing/autodocodec --system x86_64-linux
```

Every object carries a `type`. A `job` (prettified here; each is really a
single line):

```json
{
  "type": "job",
  "attrPath": ["packages", "x86_64-linux", "autodocodec"],
  "drvPath": "/nix/store/8mwsxkyklmr52jclm6q3ax0l9v6929d0-autodocodec-0.6.0.0.drv",
  "isCached": false
}
```

An attribute that fails to evaluate becomes an `error` line rather than
aborting the run:

```json
{
  "type": "error",
  "attrPath": ["checks", "x86_64-linux", "broken"],
  "error": "error: undefined variable 'foo'"
}
```

A `dependency` edge to another discovered output, reported as soon as both of
its ends are known, so these arrive mixed in with the jobs:

```json
{
  "type": "dependency",
  "attrPath": ["packages", "x86_64-linux", "autodocodec-swagger2"],
  "dependencies": [["packages", "x86_64-linux", "autodocodec"]]
}
```

One attribute can appear in several of these, each naming a few of the things
it depends on, so take their union rather than the last one you saw.
Dependencies are transitive: if `a` depends on `b` and `b` on `c`, then `a`
depends on `c` too and that edge is reported.

An `input` for the source of each of the flake's locked inputs that is in
the store, however deeply nested, once for each.
Evaluation fetches an input only when it uses it, so these include every one
it needed, along with any that were in the store already.
Each is reported as soon as it is seen in the store, which for a fetched one
is right after the attribute that fetched it, so the order of `input` and
`job` lines says nothing more.
A caller can upload them to a binary cache so that the next evaluation
substitutes them instead of fetching them again.

```json
{
  "type": "input",
  "storePath": "/nix/store/7b8v6yfgq0mc7cbkn0jz8a3w9n1rh5sl-source"
}
```

The flake's own source is not among them, and neither is an input given by a
relative path, which lives inside the source of the flake that names it.

The last line is always this, and only ever appears once:

```json
{
  "type": "done"
}
```

Read it as the only proof that you have the whole stream. Output that stops
without it was cut short, which otherwise looks exactly like a flake with
fewer outputs.

## Fetching

A `git+` flake reference to a remote repository is fetched shallow, so only the
commit being evaluated comes over the network instead of everything it descends
from. In exchange, Nix cannot count revisions it did not fetch, so `self.revCount`
is missing and a flake that reads it fails to evaluate. Pass `--no-shallow` for
such a flake and the whole history is fetched as before.

Local repositories keep their `revCount` either way, since nothing they hand
over crosses a network and there is little to win by cutting their history
short. `github:` and `gitlab:` references are untouched too: they fetch a
tarball of the one commit and never involved git to begin with.

More invocations:

```console
$ nix run github:NorfairKing/nix-ci-eval -- --flake . --system x86_64-linux --no-dependencies
$ nix run github:NorfairKing/nix-ci-eval -- --flake . --system x86_64-linux --impure
$ nix run github:NorfairKing/nix-ci-eval -- --flake . --system x86_64-linux --no-shallow
```

Run `nix run github:NorfairKing/nix-ci-eval -- --help` for all flags.

## Config file

A program calling this can give the settings of a run in a JSON file instead
of flags:

```console
$ nix run github:NorfairKing/nix-ci-eval -- --config run.json
```

```json
{
  "flake": "github:NorfairKing/autodocodec",
  "system": "x86_64-linux",
  "dependencies": true,
  "import-from-derivation": true,
  "impure": false,
  "shallow": true,
  "only-evaluate": [["packages", "x86_64-linux", "autodocodec"]],
  "do-not-evaluate": [["checks", "x86_64-linux", "slow"]]
}
```

- `flake`: the flake reference to discover. Required.
- `system`: the system to discover outputs for. Required.
- `dependencies`, `import-from-derivation`, `impure`, `shallow`: the
  settings `--no-dependencies`, `--no-import-from-derivation`, `--impure`
  and `--no-shallow` change, with the same defaults.
- `only-evaluate`: attribute paths to evaluate, each a list of components.
  Only these, what lies nested below them, and the attribute sets on the way to
  them are evaluated, so the rest of the flake costs nothing.
  An attribute path the flake does not have is skipped silently.
  Absent or `null` means every output.
- `do-not-evaluate`: attribute paths never to evaluate, along with what lies
  nested below them. Defaults to none.

An unknown key is an error, and so is combining `--config` with a flag that
sets one of these. `--workers` and `--max-memory-size` describe the machine
rather than the run, so they remain flags.
