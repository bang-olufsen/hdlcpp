#!/bin/bash
set -e

pushd .build-x86 1>/dev/null

# The Python binding isn't covered (lcov 2 also fails on its function ranges)
find python -name "*.gcno" -delete
# lcov 2 fails on removal patterns that match nothing
IGNORE=(--ignore-errors unused,unused)

lcov -q "${IGNORE[@]}" -c -i -d . -o base.info
lcov -q "${IGNORE[@]}" -c -d . -o test.info 2>/dev/null
lcov -q "${IGNORE[@]}" -a base.info -a test.info -o total.info
lcov -q "${IGNORE[@]}" -r total.info "*usr/include/*" "*CMakeFiles*" "*/test/*" "*Catch2*" "*turtle*" \
"*pybind11*" "*python*" -o coverage.xml
genhtml -o coverage coverage.xml
echo "Coverage report can be found in $(pwd)/coverage"

popd 1>/dev/null
