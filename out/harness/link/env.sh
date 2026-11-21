# sourced: R, class paths, jbuild/jrun for the link front (the flatten classes are shared: Gate, Stub, Flattener)
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
M="$R/mod/src/main/java/io/github/lasimeri/phioffload/dp"
CPLIB="$(paste -sd: "$R/out/harness/classpath.txt"):$HOME/.minecraft/versions/26.3/26.3.jar"
CPB="$CPLIB:$R/out/harness/boot/classes:$R/out/harness/flatten/classes:$R/out/harness/link/classes"
jbuild() { # jbuild <classes dir> file.java...
  local d="$1"; shift
  cd "$R" && flock "$R/out/harness/run.lock" javac -Xlint:all -Werror -cp "$CPB" -d "$d" "$@"
}
jrun() { # jrun Class args...
  ( cd "$R/out/harness/link/run" && flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED -cp "$CPB" "$@" )
}
build_all() {
  jbuild "$R/out/harness/flatten/classes" "$M/noise/NoiseBlock.java" "$M/link/NoiseReader.java" "$M/spline/SplineFlattener.java" "$M/flatten/SamplerTree.java" "$M/flatten/Flattener.java" \
    out/harness/flatten/Stub.java out/harness/flatten/Gate.java || return 1
  jbuild "$R/out/harness/link/classes" out/harness/link/LinkGate.java out/harness/link/LinkBench.java || return 1
  bash "$R/out/harness/link/build-so.sh" || return 1
}
