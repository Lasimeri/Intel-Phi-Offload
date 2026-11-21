#!/bin/bash
# condensed bytecode: drop the try/finally close tail and the exception tables
awk '/Exception table/{skip=1} /^  [a-z]/{skip=0} skip{next} {print}' "$1" | sed -E 's#// (Interface)?Method ##; s#DensitySampler\.sample[A-Za-z]*:\(LSamplerContext;[A-Za-z;]*\)#child#' | cut -c1-120 | awk '{print}' | grep -v -P '^\s*$' 
