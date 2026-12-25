# fetch-tree.sh in the build sandbox, against a plugin and the Nix it
# is built for: what fetch-tree.nix leaves out, the read from the cache
# without the archive and every directory's listing
{
  runCommand,
  python3,
  nix,
  plugin,
}:
runCommand "nix-tarmac-fetch-tree-warm"
  {
    nativeBuildInputs = [
      nix
      python3
    ];
  }
  ''
    export HOME=$TMPDIR
    bash ${./fetch-tree.sh} ${plugin}/lib/nix/plugins "$TMPDIR/tar" src.tar.gz
    bash ${./fetch-tree.sh} ${plugin}/lib/nix/plugins "$TMPDIR/zip" src.zip
    touch $out
  ''
