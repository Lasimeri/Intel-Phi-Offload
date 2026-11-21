# sourced: R, CP (compile and run class path), build function for the flatten front
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
CPLIB="$(paste -sd: "$R/out/harness/classpath.txt"):$HOME/.minecraft/versions/26.3/26.3.jar"
CPB="$CPLIB:$R/out/harness/boot/classes:$R/out/harness/flatten/classes"
jbuild() { # jbuild file.java...
  cd "$R" && flock "$R/out/harness/run.lock" javac -Xlint:all -Werror -cp "$CPB" -d "$R/out/harness/flatten/classes" "$@"
}
jrun() { # jrun Class args...
  ( cd "$R/out/harness/flatten/run" && flock "$R/out/harness/run.lock" java -Xmx1g -cp "$CPB" "$@" )
}
