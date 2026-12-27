#!/bin/sh
# The GLSL corpus through glslangValidator (gles-backend P1, task 2.5):
# d3d8_glsl_split writes every text it makes (GLSL_CORPUS) and the census
# shaders when GLSL_CENSUS_KEYS is set; each text is compiled (ES 3.00 by its
# #version line, the stage by its extension) and each corpus.txt pair is
# linked. Exit 77 (a ctest skip) without glslangValidator.
#
#   glslang_corpus.sh <d3d8_glsl_split binary> <out dir>
#
# GLSLANG_VALIDATOR picks the binary. The errors are in <out dir>/errors.txt.
set -u
split=$1
out=$2
gv=${GLSLANG_VALIDATOR:-$(command -v glslangValidator 2>/dev/null)}
if [ -z "$gv" ] || [ ! -x "$gv" ]; then
    echo "glslang_corpus: no glslangValidator on this host; skipped"
    exit 77
fi
rm -rf "$out"
mkdir -p "$out"
# The split test's own verdict is its ctest's; here only the files count.
GLSL_CORPUS=$out "$split" >"$out/split.log" 2>&1
if [ ! -s "$out/corpus.txt" ]; then
    echo "FAIL: d3d8_glsl_split wrote no corpus (see $out/split.log)"
    exit 1
fi
cd "$out" || exit 1
: >errors.txt
nc=0 bc=0 nl=0 bl=0
for f in $(awk '$1 == "V" || $1 == "F" { print $2 }' corpus.txt); do
    nc=$((nc + 1))
    if ! "$gv" "$f" >log.tmp 2>&1; then
        bc=$((bc + 1))
        { echo "== compile $f"; grep -E 'ERROR|error' log.tmp; } >>errors.txt
    fi
done
while read -r k a b; do
    [ "$k" = L ] || continue
    nl=$((nl + 1))
    if ! "$gv" -l "$a" "$b" >log.tmp 2>&1; then
        bl=$((bl + 1))
        { echo "== link $a $b"; grep -E 'ERROR|error' log.tmp; } >>errors.txt
    fi
done <corpus.txt
rm -f log.tmp
echo "glslang_corpus: $("$gv" --version | head -1): $nc texts, $bc failed to compile;" \
     "$nl links, $bl failed"
if [ "$bc" != 0 ] || [ "$bl" != 0 ]; then
    head -40 errors.txt
    exit 1
fi
exit 0
