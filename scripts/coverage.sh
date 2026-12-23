#!/bin/bash
set -e

pushd .build-x86 1>/dev/null

# Only the unit tests: the Python binding is exercised from Python
lcov -q -c -i -d test -o base.info
lcov -q -c -d test -o test.info
lcov -q -a base.info -a test.info -o total.info
lcov -q -r total.info "/usr/include/*" "*/test/*" "*/src/external/*" -o coverage.xml
genhtml -o coverage coverage.xml
echo "Coverage report can be found in $(pwd)/coverage"

popd 1>/dev/null
