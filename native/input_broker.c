#include "input_broker.h"

#include <stdatomic.h>

/* One broker per serialized embedded execution. A depth counter merges nested
 * Python stream adapters and the native builtins.input implementation into a
 * single BEGIN/END edge pair. It deliberately has no keyboard/focus behavior. */
static PyObject *g_marker_stream = NULL; /* owned while a session is active */
static atomic_int g_wait_depth = ATOMIC_VAR_INIT(0);

int pyspace_input_broker_begin_session(PyObject *terminal_output_stream) {
    if (terminal_output_stream == NULL) return -1;
    Py_INCREF(terminal_output_stream);
    Py_XDECREF(g_marker_stream);
    g_marker_stream = terminal_output_stream;
    atomic_store_explicit(&g_wait_depth, 0, memory_order_release);
    return 0;
}

void pyspace_input_broker_end_session(void) {
    atomic_store_explicit(&g_wait_depth, 0, memory_order_release);
    Py_CLEAR(g_marker_stream);
}

void pyspace_input_broker_report(int waiting) {
    int emit = 0;
    if (waiting) {
        int previous = atomic_fetch_add_explicit(&g_wait_depth, 1, memory_order_acq_rel);
        emit = previous == 0;
    } else {
        int current = atomic_load_explicit(&g_wait_depth, memory_order_acquire);
        while (current > 0) {
            if (atomic_compare_exchange_weak_explicit(&g_wait_depth, &current, current - 1,
                    memory_order_acq_rel, memory_order_acquire)) {
                emit = current == 1;
                break;
            }
        }
    }

    if (!emit || g_marker_stream == NULL) return;

    /* A marker write must never replace an exception from the read being
     * unwound. The retained PTY stream also survives user sys.stdout changes. */
    PyObject *saved_type = NULL, *saved_value = NULL, *saved_traceback = NULL;
    if (PyErr_Occurred()) PyErr_Fetch(&saved_type, &saved_value, &saved_traceback);

    const char *marker = waiting
            ? "\033]777;PYSPACE_INPUT_BEGIN\007"
            : "\033]777;PYSPACE_INPUT_END\007";
    if (PyFile_WriteString(marker, g_marker_stream) == 0) {
        PyObject *flushed = PyObject_CallMethod(g_marker_stream, "flush", NULL);
        if (flushed == NULL) PyErr_Clear();
        Py_XDECREF(flushed);
    } else {
        PyErr_Clear();
    }

    if (saved_type != NULL) PyErr_Restore(saved_type, saved_value, saved_traceback);
}
