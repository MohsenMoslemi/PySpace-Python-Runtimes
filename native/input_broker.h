#ifndef PYSPACE_INPUT_BROKER_H
#define PYSPACE_INPUT_BROKER_H

#include <Python.h>

/* Start/end one embedded terminal execution. The stream is retained so user
 * reassignment of sys.stdout cannot disable private input-state notifications. */
int pyspace_input_broker_begin_session(PyObject *terminal_output_stream);
void pyspace_input_broker_end_session(void);
void pyspace_input_broker_report(int waiting);

#endif /* PYSPACE_INPUT_BROKER_H */
