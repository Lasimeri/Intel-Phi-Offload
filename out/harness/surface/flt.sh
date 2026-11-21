#!/bin/bash
# compact view of a javap -c dump: drops loads, stores, dups, pops
sed 's/^ *\([0-9]*\): /\1 /' "$1" | grep -v -P '^\d+ (aload|astore|dup|pop|iload|istore|aconst_null)|^$|Compiled from' | sed 's/net\/minecraft\/world\/level\/levelgen\/material\///g; s/net\/minecraft\/world\/level\/levelgen\///g; s/net\/minecraft\///g' | cut -c1-190
