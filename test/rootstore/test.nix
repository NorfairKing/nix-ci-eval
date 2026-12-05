# Runs the tool as root against a NixOS machine's own store, which NixOS
# mounts read-only.
# As root the tool opens that store directly rather than through the daemon,
# and Nix then has to remount it writable for this process, which it only does
# from inside a private mount namespace so the host mount table is left alone.
# The other tests point the tool at a throwaway store it owns, which never
# needs a remount, so only a real root-on-NixOS run covers this.
{ pkgs, nix-ci-eval }:
let
  inherit (pkgs.stdenv.hostPlatform) system;

  # No inputs, so it evaluates offline; instantiating its one derivation
  # writes to the store, which is what needs the remount.
  fixture = pkgs.writeTextDir "flake.nix" ''
    {
      outputs = _: {
        checks.${system}.root = derivation {
          name = "root";
          system = "${system}";
          builder = "/bin/sh";
          args = [ "-c" "echo root > $out" ];
        };
      };
    }
  '';
in
pkgs.testers.runNixOSTest {
  name = "nix-ci-eval-root-store-test";

  nodes.machine = {
    environment.systemPackages = [ nix-ci-eval pkgs.jq ];
  };

  testScript = ''
    machine.wait_for_unit("multi-user.target")

    # Without a read-only store there is nothing to remount and this test
    # would pass whether or not the tool sets up the namespace.
    machine.succeed("findmnt --noheadings --output OPTIONS /nix/store | grep -E '(^|,)ro(,|$)'")

    machine.succeed("cp -r ${fixture} /root/flake && chmod -R u+w /root/flake")
    machine.succeed("nix-ci-eval --flake path:/root/flake --system ${system} > /root/out.json")
    print(machine.succeed("cat /root/out.json"))
    machine.succeed(
      "jq -e --slurp 'map(select(.type != \"input\") | .type) == [\"job\", \"done\"]' /root/out.json"
    )
  '';
}
