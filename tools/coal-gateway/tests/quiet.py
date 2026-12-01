"""A unittest entry point whose output does not depend on timing: the result line carries no durations, and nothing at all is
printed about a passing run beyond "Ran N tests" and "OK" (the test kit's determinism check compares the output of two runs)."""
import io
import sys
import unittest
import warnings


def main():
    warnings.simplefilter("ignore", ResourceWarning)             # a leaked socket is not a difference between runs
    stream = io.StringIO()
    program = unittest.main(module="__main__", testRunner=unittest.TextTestRunner(stream=stream, verbosity=0), exit=False)
    result = program.result
    if result.wasSuccessful():
        print("Ran %d tests" % result.testsRun)
        print("OK")
        sys.exit(0)
    sys.stdout.write(stream.getvalue())
    sys.exit(1)
