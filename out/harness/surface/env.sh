# source this from the project root: defines R, CP, and the two helpers jc (javac) and jr (java)
R="/media/1TB-NVMe/Phi-Projects/Intel Phi Worldgen/offload"
S="$R/out/harness/surface"
LIBS="$(paste -sd: "$R/out/harness/classpath.txt")"
CP="$LIBS:$HOME/.minecraft/versions/26.3/26.3.jar:$R/out/harness/boot/classes"
jc() { flock "$R/out/harness/run.lock" javac -Xlint:all -Werror -cp "$S/classes:$CP" -d "$S/classes" "$@"; }
jr() { ( cd "$S/run" && flock "$R/out/harness/run.lock" java -Xmx1g --enable-native-access=ALL-UNNAMED -cp "$S/classes:$CP" "$@" ); }
