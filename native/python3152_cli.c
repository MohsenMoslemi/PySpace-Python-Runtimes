/* Standalone Android command-line entry point for the embedded CPython prefix.
 * The launcher is linked against the exact libpython shipped with this build;
 * PYTHONHOME and LD_LIBRARY_PATH are supplied by AndroidTerminalShell.
 */
#include <Python.h>

int main(int argc, char **argv) {
    return Py_BytesMain(argc, argv);
}
