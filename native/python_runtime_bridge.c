#define _POSIX_C_SOURCE 200809L
#include <jni.h>
#include "pyspace_execution_cancel.h"
#include "input_broker.h"
#include <stdint.h>
#include <Python.h>
#include <pthread.h>
#include <fcntl.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>

/*
 * Minimal process-lifetime CPython bridge for Android; built separately for each runtime version.
 *
 * The Python shared library is linked at build time and shipped in jniLibs.
 * The pure-Python standard library and extension modules are installed under
 * the app-private prefix supplied to nativeInitialize().
 */
static pthread_mutex_t g_init_mutex = PTHREAD_MUTEX_INITIALIZER;
/* cwd and Python stream redirection are process/interpreter global. */
static pthread_mutex_t g_exec_mutex = PTHREAD_MUTEX_INITIALIZER;
/* Cancellation is generation-based so Stop cannot be erased by JNI startup. */
static PySpaceExecutionCancelState g_execution_cancel = PYSPACE_EXECUTION_CANCEL_STATE_INIT;

static int pyspace_cancellation_requested(void) {
    return pyspace_execution_cancelled(&g_execution_cancel);
}
static int g_terminal_streams_active = 0; /* protected by g_exec_mutex + GIL */
/* Valid only while g_exec_mutex is held by the executing JNI call. */
static JNIEnv *g_output_env = NULL;
static jobject g_output_callback = NULL;
static jmethodID g_output_method = NULL;
static PyObject *g_output_buffer = NULL;
/* Output is handed to Android in bounded batches, not once per Python line. */
static int64_t g_output_last_flush_ns = 0;
#define PYSPACE_OUTPUT_BATCH_CHARS 8192
#define PYSPACE_OUTPUT_MAX_LATENCY_NS 33000000LL
static jobject g_input_callback = NULL;
static jmethodID g_input_method = NULL;
static void flush_native_output(int force);
static char *copy_jstring(JNIEnv *env, jstring value);

/* JNI NewStringUTF expects Modified UTF-8, while CPython exposes standard
 * UTF-8. Convert through explicit UTF-16LE so emoji and other supplementary
 * characters survive Console callbacks and return values. */
static jstring jstring_from_python_unicode(JNIEnv *env, PyObject *value) {
    if (value == NULL || !PyUnicode_Check(value)) return NULL;
    PyObject *encoded = PyUnicode_AsEncodedString(value, "utf-16-le", "strict");
    if (encoded == NULL) return NULL;
    char *bytes = NULL;
    Py_ssize_t length = 0;
    if (PyBytes_AsStringAndSize(encoded, &bytes, &length) != 0 ||
        (length & 1) != 0 || length / 2 > 2147483647) {
        Py_DECREF(encoded);
        return NULL;
    }
    jstring result = (*env)->NewString(env, (const jchar *)bytes, (jsize)(length / 2));
    Py_DECREF(encoded);
    return result;
}

static jstring jstring_from_utf8(JNIEnv *env, const char *value) {
    if (value == NULL) return NULL;
    PyObject *unicode = PyUnicode_DecodeUTF8(value, (Py_ssize_t)strlen(value), "strict");
    if (unicode == NULL) return NULL;
    jstring result = jstring_from_python_unicode(env, unicode);
    Py_DECREF(unicode);
    return result;
}

/* Java input values are length-delimited UTF-16 strings, not C strings.
 * Decode them with their explicit length so embedded NUL characters remain
 * valid Python input instead of being rejected by copy_jstring(). */
static PyObject *python_unicode_from_jstring(JNIEnv *env, jstring value) {
    if (value == NULL) return NULL;
    jsize units = (*env)->GetStringLength(env, value);
    const jchar *chars = (*env)->GetStringChars(env, value, NULL);
    if (chars == NULL) return NULL;
    /* Android ABIs supported by this runtime are little-endian. Specify the
     * byte order explicitly: byteorder=0 enables BOM auto-detection and would
     * consume a leading U+FEFF from the user's input instead of preserving it
     * as ordinary text. JNI jchar values are native-endian UTF-16 code units. */
    int byteorder = -1;
    PyObject *result = PyUnicode_DecodeUTF16(
            (const char *)chars, (Py_ssize_t)units * (Py_ssize_t)sizeof(jchar),
            "strict", &byteorder);
    (*env)->ReleaseStringChars(env, value, chars);
    return result;
}

static PyObject *pyspace_input(PyObject *self, PyObject *args, PyObject *kwargs) {
    (void)self;
    static char *keywords[] = {"prompt", NULL};
    PyObject *prompt = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|U:input", keywords, &prompt)) return NULL;
    /* input() can be reached from a Python line that has already performed
     * side effects. Observe Stop before emitting a prompt or entering the
     * blocking Kotlin hand-off, rather than waiting for the next trace event. */
    if (pyspace_cancellation_requested()) {
        PyErr_SetString(PyExc_KeyboardInterrupt, "Execution stopped by user");
        return NULL;
    }
    /* Write the prompt as a Python Unicode object rather than routing it
     * through a NUL-terminated UTF-8 C string. Python strings may legally
     * contain embedded NULs and supplementary Unicode characters. */
    if (prompt != NULL) {
        PyObject *stdout_object = PySys_GetObject("stdout"); /* borrowed */
        if (stdout_object == NULL ||
            PyFile_WriteObject(prompt, stdout_object, Py_PRINT_RAW) != 0) {
            return NULL;
        }
    }
    flush_native_output(1);
    if (g_output_env == NULL || g_input_callback == NULL || g_input_method == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "Interactive input is unavailable in this execution context");
        return NULL;
    }
    /* Stop may arrive while the prompt is being flushed. Do not enqueue a
     * stale Console prompt after cancellation has already been requested. */
    if (pyspace_cancellation_requested()) {
        PyErr_SetString(PyExc_KeyboardInterrupt, "Execution stopped by user");
        return NULL;
    }
    PyObject *empty_prompt = prompt == NULL ? PyUnicode_FromString("") : NULL;
    PyObject *prompt_object = prompt != NULL ? prompt : empty_prompt;
    jstring prompt_value = jstring_from_python_unicode(g_output_env, prompt_object);
    Py_XDECREF(empty_prompt);
    if (prompt_value == NULL) return NULL;
    jstring response = (jstring)(*g_output_env)->CallObjectMethod(
            g_output_env, g_input_callback, g_input_method, prompt_value);
    (*g_output_env)->DeleteLocalRef(g_output_env, prompt_value);
    if ((*g_output_env)->ExceptionCheck(g_output_env)) {
        (*g_output_env)->ExceptionClear(g_output_env);
        PyErr_SetString(PyExc_KeyboardInterrupt, "Input was cancelled");
        return NULL;
    }
    if (response == NULL) {
        PyErr_SetString(PyExc_KeyboardInterrupt, "Input was cancelled");
        return NULL;
    }
    /* Stop can race with the user's submission while the synchronous JNI
     * callback is returning. Check again before accepting the response: in
     * expressions such as consume(input()), otherwise the surrounding call
     * could run before the next Python trace event observes cancellation. */
    if (pyspace_cancellation_requested()) {
        (*g_output_env)->DeleteLocalRef(g_output_env, response);
        PyErr_SetString(PyExc_KeyboardInterrupt, "Execution stopped by user");
        return NULL;
    }
    PyObject *result = python_unicode_from_jstring(g_output_env, response);
    (*g_output_env)->DeleteLocalRef(g_output_env, response);
    if (result == NULL) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_UnicodeError, "Input contains invalid Unicode");
        return NULL;
    }
    return result;
}

static PyMethodDef pyspace_input_method = {
    "input", (PyCFunction)(void(*)(void))pyspace_input, METH_VARARGS | METH_KEYWORDS,
    "Read a line from the PySpace interactive Console."
};

/* Terminal-mode input reads through the fresh per-run sys.stdin wrapper rather
 * than libc's process-global stdin buffer. This prevents unread bytes from one
 * PTY session leaking into the next while retaining input(prompt) semantics. */
/* Private terminal notifications are emitted by the separate native Input
 * Broker. Python stdin adapters and native builtins.input share its state. */
static void pyspace_terminal_input_state(int waiting) {
    pyspace_input_broker_report(waiting);
}

static PyObject *pyspace_native_input_state(PyObject *self, PyObject *arg) {
    (void)self;
    int waiting = PyObject_IsTrue(arg);
    if (waiting < 0) return NULL;
    pyspace_input_broker_report(waiting);
    Py_RETURN_NONE;
}

static PyMethodDef pyspace_native_input_state_method = {
    "__pyspace_native_input_state", (PyCFunction)pyspace_native_input_state, METH_O,
    "Report a stdin wait edge to the native PySpace Input Broker."
};

static PyObject *pyspace_terminal_input(PyObject *self, PyObject *args, PyObject *kwargs) {
    (void)self;
    static char *keywords[] = {"prompt", NULL};
    PyObject *prompt = NULL;
    if (!PyArg_ParseTupleAndKeywords(args, kwargs, "|U:input", keywords, &prompt)) return NULL;
    if (pyspace_cancellation_requested()) {
        PyErr_SetString(PyExc_KeyboardInterrupt, "Execution stopped by user");
        return NULL;
    }
    PyObject *stdout_object = PySys_GetObject("stdout");
    if (prompt != NULL && (stdout_object == NULL ||
        PyFile_WriteObject(prompt, stdout_object, Py_PRINT_RAW) != 0)) return NULL;
    if (stdout_object != NULL) {
        PyObject *flushed = PyObject_CallMethod(stdout_object, "flush", NULL);
        if (flushed == NULL) return NULL;
        Py_DECREF(flushed);
    }
    PyObject *stdin_object = PySys_GetObject("stdin");
    if (stdin_object == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "Terminal input stream is unavailable");
        return NULL;
    }
    pyspace_terminal_input_state(1);
    PyObject *line = PyObject_CallMethod(stdin_object, "readline", NULL);
    /* Preserve a pending Python exception while writing the end marker. */
    PyObject *saved_type = NULL, *saved_value = NULL, *saved_traceback = NULL;
    if (line == NULL && PyErr_Occurred())
        PyErr_Fetch(&saved_type, &saved_value, &saved_traceback);
    pyspace_terminal_input_state(0);
    if (saved_type != NULL) PyErr_Restore(saved_type, saved_value, saved_traceback);
    if (line == NULL) return NULL;
    if (!PyUnicode_Check(line)) {
        Py_DECREF(line);
        PyErr_SetString(PyExc_TypeError, "Terminal input stream must return text");
        return NULL;
    }
    Py_ssize_t length = PyUnicode_GET_LENGTH(line);
    if (length == 0) {
        Py_DECREF(line);
        PyErr_SetString(PyExc_EOFError, "EOF when reading a line");
        return NULL;
    }
    PyObject *result = PyUnicode_READ_CHAR(line, length - 1) == '\n'
            ? PyUnicode_Substring(line, 0, length - 1) : Py_NewRef(line);
    Py_DECREF(line);
    if (pyspace_cancellation_requested()) {
        Py_XDECREF(result);
        PyErr_SetString(PyExc_KeyboardInterrupt, "Execution stopped by user");
        return NULL;
    }
    return result;
}

static PyMethodDef pyspace_terminal_input_method = {
    "input", (PyCFunction)(void(*)(void))pyspace_terminal_input, METH_VARARGS | METH_KEYWORDS,
    "Read a line from the PySpace native terminal."
};

static int64_t monotonic_time_ns(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return 0;
    return (int64_t)now.tv_sec * 1000000000LL + (int64_t)now.tv_nsec;
}

static void flush_native_output(int force) {
    if (g_output_env == NULL || g_output_callback == NULL || g_output_method == NULL || g_output_buffer == NULL) return;

    /* StringIO.tell() is constant-time and avoids copying the entire output
     * buffer with getvalue() on every Python trace-line event. */
    if (!force) {
        PyObject *position = PyObject_CallMethod(g_output_buffer, "tell", NULL);
        if (position == NULL) { PyErr_Clear(); return; }
        Py_ssize_t buffered = PyLong_AsSsize_t(position);
        Py_DECREF(position);
        if (PyErr_Occurred()) { PyErr_Clear(); return; }
        int64_t now = monotonic_time_ns();
        int latency_elapsed = g_output_last_flush_ns == 0 || now == 0 ||
                now - g_output_last_flush_ns >= PYSPACE_OUTPUT_MAX_LATENCY_NS;
        if (buffered < PYSPACE_OUTPUT_BATCH_CHARS && !latency_elapsed) return;
        if (buffered <= 0) return;
    }

    PyObject *chunk = PyObject_CallMethod(g_output_buffer, "getvalue", NULL);
    if (chunk == NULL) { PyErr_Clear(); return; }
    if (!PyUnicode_Check(chunk) || (!force && PyUnicode_GetLength(chunk) < 1)) {
        Py_DECREF(chunk);
        return;
    }
    Py_ssize_t length = PyUnicode_GetLength(chunk);
    if (length > 0) {
        /* Convert directly from Python Unicode to JNI UTF-16. An intermediate
         * PyUnicode_AsUTF8() used only as an emptiness/validity check would
         * allocate/cache a second representation before the UTF-16 conversion. */
        int delivered = 0;
        jstring text = jstring_from_python_unicode(g_output_env, chunk);
        if (text != NULL) {
            (*g_output_env)->CallVoidMethod(g_output_env, g_output_callback, g_output_method, text);
            (*g_output_env)->DeleteLocalRef(g_output_env, text);
            if ((*g_output_env)->ExceptionCheck(g_output_env)) {
                /* Keep the captured text so the final return payload can still
                 * carry it if the live Console callback temporarily fails. */
                (*g_output_env)->ExceptionClear(g_output_env);
            } else {
                delivered = 1;
            }
        } else if (PyErr_Occurred()) {
            PyErr_Clear();
        }
        /* Never discard buffered output unless the Java callback accepted it.
         * This also preserves text when UTF-16 allocation/conversion fails. */
        if (delivered) {
            PyObject *seeked = PyObject_CallMethod(g_output_buffer, "seek", "i", 0);
            PyObject *truncated = seeked != NULL
                    ? PyObject_CallMethod(g_output_buffer, "truncate", "i", 0) : NULL;
            Py_XDECREF(seeked);
            Py_XDECREF(truncated);
            if (PyErr_Occurred()) PyErr_Clear();
            g_output_last_flush_ns = monotonic_time_ns();
        }
    }
    Py_DECREF(chunk);
}

static int pyspace_execution_trace(PyObject *obj, PyFrameObject *frame, int what, PyObject *arg) {
    (void)obj; (void)frame; (void)arg;
    /* Output written by a Python statement is available by the next line event.
     * Avoid calling StringIO.getvalue() for every call/return event: that adds
     * substantial JNI and allocation overhead in deeply nested Python code.
     * Exception events are also flushed so the last output is not held back. */
    if (what == PyTrace_LINE || what == PyTrace_EXCEPTION) {
        flush_native_output(0);
        if (g_terminal_streams_active) {
            PyObject *out = PySys_GetObject("stdout"); /* borrowed */
            PyObject *err = PySys_GetObject("stderr"); /* borrowed */
            PyObject *flushed = out ? PyObject_CallMethod(out, "flush", NULL) : NULL;
            if (flushed == NULL) PyErr_Clear(); else Py_DECREF(flushed);
            flushed = err ? PyObject_CallMethod(err, "flush", NULL) : NULL;
            if (flushed == NULL) PyErr_Clear(); else Py_DECREF(flushed);
        }
    }
    /* Keep cancellation checks on every trace event for responsive stopping. */
    if (pyspace_cancellation_requested()) {
        PyErr_SetString(PyExc_KeyboardInterrupt, "Execution stopped by user");
        return -1;
    }
    return 0;
}

static int g_initialized = 0;
/* Persistent per-notebook globals. Access is serialized by g_exec_mutex and the GIL. */
static PyObject *g_notebook_sessions = NULL;

static void throw_runtime(JNIEnv *env, const char *message) {
    jclass cls = (*env)->FindClass(env, "java/lang/IllegalStateException");
    if (cls != NULL) {
        (*env)->ThrowNew(env, cls, message != NULL ? message : "Python runtime initialization failed");
    }
}

static void throw_python_error(JNIEnv *env, const char *fallback) {
    const char *message = fallback;
    PyObject *type = NULL;
    PyObject *value = NULL;
    PyObject *traceback = NULL;
    if (PyErr_Occurred()) {
        PyErr_Fetch(&type, &value, &traceback);
        PyErr_NormalizeException(&type, &value, &traceback);
        PyObject *text = value != NULL ? PyObject_Str(value) : NULL;
        if (text != NULL) {
            const char *utf8 = PyUnicode_AsUTF8(text);
            if (utf8 != NULL) message = utf8;
            /* ThrowNew copies the message before the temporary object is released. */
            throw_runtime(env, message);
            Py_DECREF(text);
        } else {
            throw_runtime(env, message);
        }
        Py_XDECREF(type);
        Py_XDECREF(value);
        Py_XDECREF(traceback);
        PyErr_Clear();
    } else {
        throw_runtime(env, message);
    }
}

/* Convert Java UTF-16 to standard UTF-8. JNI GetStringUTFChars exposes
 * Modified UTF-8 (including a non-standard encoding for NUL and surrogate
 * pairs), which must never be passed directly to CPython's UTF-8 APIs. */
static char *copy_jstring(JNIEnv *env, jstring value) {
    if (value == NULL) return NULL;
    jsize units = (*env)->GetStringLength(env, value);
    const jchar *chars = (*env)->GetStringChars(env, value, NULL);
    if (chars == NULL) return NULL;
    if ((size_t)units > (SIZE_MAX - 1) / 4) {
        (*env)->ReleaseStringChars(env, value, chars);
        return NULL;
    }
    size_t capacity = (size_t)units * 4 + 1;
    char *copy = (char *)malloc(capacity);
    if (copy == NULL) {
        (*env)->ReleaseStringChars(env, value, chars);
        return NULL;
    }
    size_t out = 0;
    int valid = 1;
    for (jsize i = 0; i < units && valid; ++i) {
        uint32_t cp = chars[i];
        if (cp == 0) { valid = 0; break; } /* C API inputs are NUL-terminated. */
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (i + 1 >= units || chars[i + 1] < 0xDC00 || chars[i + 1] > 0xDFFF) {
                valid = 0; break;
            }
            cp = 0x10000 + (((uint32_t)cp - 0xD800) << 10) + ((uint32_t)chars[++i] - 0xDC00);
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            valid = 0; break;
        }
        if (cp <= 0x7F) {
            copy[out++] = (char)cp;
        } else if (cp <= 0x7FF) {
            copy[out++] = (char)(0xC0 | (cp >> 6));
            copy[out++] = (char)(0x80 | (cp & 0x3F));
        } else if (cp <= 0xFFFF) {
            copy[out++] = (char)(0xE0 | (cp >> 12));
            copy[out++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            copy[out++] = (char)(0x80 | (cp & 0x3F));
        } else {
            copy[out++] = (char)(0xF0 | (cp >> 18));
            copy[out++] = (char)(0x80 | ((cp >> 12) & 0x3F));
            copy[out++] = (char)(0x80 | ((cp >> 6) & 0x3F));
            copy[out++] = (char)(0x80 | (cp & 0x3F));
        }
    }
    (*env)->ReleaseStringChars(env, value, chars);
    if (!valid) { free(copy); return NULL; }
    copy[out] = '\0';
    return copy;
}

/* Build filesystem paths without fixed-size buffers. Returns heap memory. */
static char *append_path_suffix(const char *base, const char *suffix) {
    if (base == NULL || suffix == NULL) return NULL;
    size_t base_len = strlen(base), suffix_len = strlen(suffix);
    if (base_len > SIZE_MAX - suffix_len - 1) return NULL;
    char *result = (char *)malloc(base_len + suffix_len + 1);
    if (result == NULL) return NULL;
    memcpy(result, base, base_len);
    memcpy(result + base_len, suffix, suffix_len + 1);
    return result;
}

static char *directory_from_filename(const char *filename, const char *fallback) {
    if (filename == NULL) return fallback != NULL ? strdup(fallback) : NULL;
    char *directory = strdup(filename);
    if (directory == NULL) return NULL;
    char *slash = strrchr(directory, '/');
    if (slash == NULL) {
        free(directory);
        return fallback != NULL ? strdup(fallback) : NULL;
    }
    if (slash == directory) slash[1] = '\0';
    else *slash = '\0';
    return directory;
}

/* Restore sys.path without replacing the original list object. Other Python
 * modules may retain a reference to sys.path, so restoring only the sys
 * attribute would leave those references pointing at a polluted list. */
static int restore_sys_path(PyObject *sys, PyObject *original_list,
                             PyObject *snapshot) {
    if (sys == NULL || original_list == NULL || snapshot == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "Could not restore Python import paths");
        return -1;
    }
    if (PyList_Check(original_list) && PyList_Check(snapshot)) {
        if (PyList_SetSlice(original_list, 0, PyList_GET_SIZE(original_list), snapshot) == 0) {
            /* Restore the exact list object even if user code reassigned sys.path. */
            if (PyObject_SetAttrString(sys, "path", original_list) == 0) return 0;
            PyErr_Clear();
        } else {
            PyErr_Clear();
        }
    }
    /* Last-resort fallback: expose a clean snapshot if in-place restoration
     * or reattaching the original object could not be completed. */
    return PyObject_SetAttrString(sys, "path", snapshot);
}

/* Report process-state cleanup failures through the captured Console output.
 * Cleanup must not silently leave process-global Python state contaminated. */
static void record_cleanup_error(PyObject *stream, const char *message) {
    if (PyErr_Occurred()) PyErr_Clear();
    if (stream == NULL || message == NULL) return;
    PyObject *written = PyObject_CallMethod(stream, "write", "s", message);
    Py_XDECREF(written);
    if (PyErr_Occurred()) PyErr_Clear();
}

/* CPython runs in the dedicated :python_runtime Android process. Android may
 * start that process with an inherited cwd which is intentionally inaccessible
 * under app sandbox/SELinux policy (open(".") can fail with EACCES). There is no
 * caller process state to preserve here: this private host owns its cwd and
 * TMPDIR for its entire lifetime. Configure those directly instead of trying
 * to open/restore the inherited directory descriptor. */

/* Bump this value whenever the JNI contract or runtime-loading semantics change.
 * Kotlin and installed runtime manifests use the same compatibility identifier. */
#define PYSPACE_NATIVE_BRIDGE_ABI 4

JNIEXPORT jint JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativeBridgeAbi(
        JNIEnv *env, jobject thiz) {
    (void)env;
    (void)thiz;
    return (jint)PYSPACE_NATIVE_BRIDGE_ABI;
}

JNIEXPORT jstring JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativeInitialize(
        JNIEnv *env, jobject thiz, jstring home_value,
        jstring working_dir_value, jstring temp_dir_value) {
    (void)thiz;
    pthread_mutex_lock(&g_init_mutex);
    if (g_initialized) {
        /* PyEval_SaveThread() releases the GIL after the first successful
         * initialization. A repeated INITIALIZE request must therefore not
         * call jstring_from_utf8(), because that helper enters CPython's
         * Unicode API and would do so without the GIL. Py_GetVersion() returns
         * an ASCII-only static string, so convert it directly through JNI. */
        const char *version = Py_GetVersion();
        jstring result = (*env)->NewStringUTF(
                env, version != NULL ? version : "Python initialized");
        pthread_mutex_unlock(&g_init_mutex);
        return result;
    }

    char *home = copy_jstring(env, home_value);
    char *working_dir = copy_jstring(env, working_dir_value);
    char *temp_dir = copy_jstring(env, temp_dir_value);
    if (home == NULL || working_dir == NULL || temp_dir == NULL) {
        free(home); free(working_dir); free(temp_dir);
        pthread_mutex_unlock(&g_init_mutex);
        throw_runtime(env, "Invalid Python runtime paths");
        return NULL;
    }

    /* This is a dedicated Android service process, not the editor's process.
     * Its inherited cwd may be inaccessible (commonly EACCES on Android), so
     * never open(".") or attempt to preserve it. Establish the private runtime
     * directories directly; they intentionally remain active for host lifetime. */
    if (setenv("TMPDIR", temp_dir, 1) != 0) {
        int error_number = errno;
        char message[256];
        snprintf(message, sizeof(message),
                 "Could not configure Python temporary directory (errno=%d: %s)",
                 error_number, strerror(error_number));
        free(home); free(working_dir); free(temp_dir);
        pthread_mutex_unlock(&g_init_mutex);
        throw_runtime(env, message);
        return NULL;
    }
    if (chdir(working_dir) != 0) {
        int error_number = errno;
        char message[256];
        snprintf(message, sizeof(message),
                 "Could not open the Python working directory (errno=%d: %s)",
                 error_number, strerror(error_number));
        free(home); free(working_dir); free(temp_dir);
        pthread_mutex_unlock(&g_init_mutex);
        throw_runtime(env, message);
        return NULL;
    }

    PyConfig config;
    PyConfig_InitPythonConfig(&config);
    config.parse_argv = 0;
    config.install_signal_handlers = 0;

    PyStatus status = PyConfig_SetBytesString(&config, &config.program_name, "pyspace");
    if (!PyStatus_Exception(status)) {
        status = PyConfig_SetBytesString(&config, &config.home, home);
    }
    if (PyStatus_Exception(status)) {
        const char *error = status.err_msg != NULL ? status.err_msg : "Invalid CPython configuration";
        char message[1024];
        snprintf(message, sizeof(message), "%s", error);
        PyConfig_Clear(&config);
        free(home); free(working_dir); free(temp_dir);
        pthread_mutex_unlock(&g_init_mutex);
        throw_runtime(env, message);
        return NULL;
    }

    status = Py_InitializeFromConfig(&config);
    if (PyStatus_Exception(status)) {
        const char *error = status.err_msg != NULL ? status.err_msg : "CPython initialization failed";
        char message[1024];
        snprintf(message, sizeof(message), "%s", error);
        PyConfig_Clear(&config);
        free(home); free(working_dir); free(temp_dir);
        pthread_mutex_unlock(&g_init_mutex);
        throw_runtime(env, message);
        return NULL;
    }
    PyConfig_Clear(&config);
    free(home); free(working_dir); free(temp_dir);

    g_initialized = 1;
    const char *version = Py_GetVersion();
    /* Py_GetVersion() is an ASCII-only static string. Return it directly via
     * JNI rather than allocating a temporary PyUnicode object; this keeps the
     * initialization boundary independent of CPython's Unicode machinery. */
    jstring result = (*env)->NewStringUTF(
            env, version != NULL ? version : "Python initialized");

    /* The interpreter remains alive for the lifetime of the Android process. */
    PyEval_SaveThread();
    pthread_mutex_unlock(&g_init_mutex);
    return result;
}

JNIEXPORT jstring JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativeProbeExpression(
        JNIEnv *env, jobject thiz, jstring expression_value) {
    (void)thiz;
    if (!g_initialized) {
        throw_runtime(env, "Python runtime is not initialized");
        return NULL;
    }
    char *expression = copy_jstring(env, expression_value);
    if (expression == NULL) {
        throw_runtime(env, "Invalid Python expression");
        return NULL;
    }

    /* Serialize every interpreter entry point against execution: execution
       temporarily changes cwd, sys.path and sys streams process-wide. */
    pthread_mutex_lock(&g_exec_mutex);
    PyGILState_STATE gil = PyGILState_Ensure();
    PyObject *main_module = PyImport_AddModule("__main__");
    PyObject *globals = main_module != NULL ? PyModule_GetDict(main_module) : NULL;
    PyObject *value = globals != NULL
            ? PyRun_StringFlags(expression, Py_eval_input, globals, globals, NULL)
            : NULL;
    free(expression);

    jstring result = NULL;
    if (value == NULL) {
        throw_python_error(env, "Python expression failed");
    } else {
        PyObject *rendered = PyObject_Repr(value);
        if (rendered != NULL) {
            const char *utf8 = PyUnicode_AsUTF8(rendered);
            if (utf8 != NULL) result = jstring_from_python_unicode(env, rendered);
            Py_DECREF(rendered);
        }
        Py_DECREF(value);
        if (result == NULL && !(*env)->ExceptionCheck(env)) {
            throw_python_error(env, "Could not convert Python result");
        }
    }
    PyGILState_Release(gil);
    pthread_mutex_unlock(&g_exec_mutex);
    return result;
}


/* Build one per-execution TextIOWrapper around a duplicated PTY slave fd.
 * These wrappers are discarded after each run so input buffering cannot leak
 * into a later session.
 */
static PyObject *create_terminal_stream(int terminal_fd, const char *name, const char *mode) {
    int stream_fd = fcntl(terminal_fd, F_DUPFD_CLOEXEC, 3);
    if (stream_fd < 0) {
        PyErr_SetFromErrno(PyExc_OSError);
        return NULL;
    }
    PyObject *stream = PyFile_FromFd(stream_fd, name, mode, 1, "utf-8", "replace", NULL, 1);
    if (stream == NULL) (void)close(stream_fd);
    return stream;
}

/* Keep descriptor 0 attached for code that reads process stdin directly.
 * The terminal-mode input() implementation reads the fresh sys.stdin wrapper,
 * avoiding unread bytes in libc's process-global stdin buffer across runs.
 */
static int attach_terminal_stdin(int terminal_fd, int *saved_stdin, int *saved_flags) {
    *saved_stdin = -1;
    *saved_flags = fcntl(STDIN_FILENO, F_GETFD);
    *saved_stdin = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
    if (*saved_stdin < 0 || *saved_flags < 0 || dup2(terminal_fd, STDIN_FILENO) < 0) {
        if (*saved_stdin >= 0) {
            (void)dup2(*saved_stdin, STDIN_FILENO);
            if (*saved_flags >= 0) (void)fcntl(STDIN_FILENO, F_SETFD, *saved_flags);
            close(*saved_stdin);
            *saved_stdin = -1;
        }
        close(terminal_fd);
        return -1;
    }
    close(terminal_fd);
    return 0;
}

static int restore_terminal_stdin(int saved_stdin, int saved_flags) {
    if (saved_stdin < 0) return 0;
    int failed = 0;
    if (dup2(saved_stdin, STDIN_FILENO) < 0) failed = 1;
    if (saved_flags >= 0 && fcntl(STDIN_FILENO, F_SETFD, saved_flags) < 0) failed = 1;
    close(saved_stdin);
    return failed ? -1 : 0;
}

/* Execute one source unit. Ordinary script calls use an isolated namespace;
 * notebook calls may select a retained namespace by session id. Output is
 * returned as [PYSPACE-EXIT:n]\n<output>. Calls are serialized because cwd,
 * Python streams and the notebook-session registry are process-global. */
JNIEXPORT jstring JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativeExecuteSource(
        JNIEnv *env, jobject thiz, jstring source_value,
        jstring working_dir_value, jstring filename_value, jstring venv_value,
        jobject output_callback, jobject input_callback, jstring session_value, jint terminal_slave_fd) {
    (void)thiz;
    if (!g_initialized) { throw_runtime(env, "Python runtime is not initialized"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL; }
    char *source = copy_jstring(env, source_value);
    char *working_dir = copy_jstring(env, working_dir_value);
    char *filename = copy_jstring(env, filename_value);
    char *venv = copy_jstring(env, venv_value);
    char *session_id = copy_jstring(env, session_value);
    if (!source || !working_dir || !filename || !venv || !session_id) {
        free(source); free(working_dir); free(filename); free(venv); free(session_id);
        throw_runtime(env, "Invalid Python execution request"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    const int terminal_mode = terminal_slave_fd >= 0;
    int terminal_streams_installed = 0;
    int stdin_redirected = 0;
    int saved_stdin = -1;
    int saved_stdin_flags = -1;
    PyObject *old_stdin = NULL;
    PyObject *terminal_stdin = NULL;
    PyObject *terminal_stdout = NULL;
    PyObject *terminal_stderr = NULL;
    pthread_mutex_lock(&g_exec_mutex);
    PyGILState_STATE gil = PyGILState_Ensure();
    /* Save the directory by descriptor: unlike getcwd(), this also survives
     * renamed/unlinked working-directory paths and avoids a fixed path buffer. */
    int old_cwd_fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (old_cwd_fd < 0) {
        free(source); free(working_dir); free(filename); free(venv); free(session_id);
        PyGILState_Release(gil); pthread_mutex_unlock(&g_exec_mutex);
        throw_runtime(env, "Could not preserve the current working directory"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    if (chdir(working_dir) != 0) {
        close(old_cwd_fd);
        free(source); free(working_dir); free(filename); free(venv); free(session_id); PyGILState_Release(gil);
        pthread_mutex_unlock(&g_exec_mutex);
        throw_runtime(env, "Could not open the project directory"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    PyObject *sys = PyImport_ImportModule("sys");
    PyObject *io = PyImport_ImportModule("io");
    PyObject *string_io = io ? PyObject_CallMethod(io, "StringIO", NULL) : NULL;
    PyObject *old_stdout = sys ? PyObject_GetAttrString(sys, "stdout") : NULL;
    PyObject *old_stderr = sys ? PyObject_GetAttrString(sys, "stderr") : NULL;
    if (!sys || !io || !string_io || !old_stdout || !old_stderr) {
        Py_XDECREF(sys); Py_XDECREF(io); Py_XDECREF(string_io); Py_XDECREF(old_stdout); Py_XDECREF(old_stderr);
        if (old_cwd_fd >= 0) { (void)fchdir(old_cwd_fd); close(old_cwd_fd); old_cwd_fd = -1; }
        free(source); free(working_dir); free(filename); free(venv); free(session_id); PyGILState_Release(gil);
        pthread_mutex_unlock(&g_exec_mutex);
        throw_python_error(env, "Could not prepare Python output capture"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    jclass callback_class = output_callback != NULL ? (*env)->GetObjectClass(env, output_callback) : NULL;
    jmethodID callback_method = callback_class != NULL
            ? (*env)->GetMethodID(env, callback_class, "onOutput", "(Ljava/lang/String;)V") : NULL;
    if (output_callback != NULL && callback_method == NULL) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        Py_XDECREF(sys); Py_XDECREF(io); Py_XDECREF(string_io); Py_XDECREF(old_stdout); Py_XDECREF(old_stderr);
        if (old_cwd_fd >= 0) { (void)fchdir(old_cwd_fd); close(old_cwd_fd); old_cwd_fd = -1; }
        free(source); free(working_dir); free(filename); free(venv); free(session_id); PyGILState_Release(gil);
        pthread_mutex_unlock(&g_exec_mutex);
        throw_runtime(env, "Invalid native output callback"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    jobject callback_global = output_callback != NULL ? (*env)->NewGlobalRef(env, output_callback) : NULL;
    if (output_callback != NULL && callback_global == NULL) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (callback_class != NULL) (*env)->DeleteLocalRef(env, callback_class);
        Py_XDECREF(sys); Py_XDECREF(io); Py_XDECREF(string_io); Py_XDECREF(old_stdout); Py_XDECREF(old_stderr);
        if (old_cwd_fd >= 0) { (void)fchdir(old_cwd_fd); close(old_cwd_fd); old_cwd_fd = -1; }
        free(source); free(working_dir); free(filename); free(venv); free(session_id);
        PyGILState_Release(gil); pthread_mutex_unlock(&g_exec_mutex);
        throw_runtime(env, "Could not retain the native output callback"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    jclass input_class = input_callback != NULL ? (*env)->GetObjectClass(env, input_callback) : NULL;
    jmethodID input_method = input_class != NULL
            ? (*env)->GetMethodID(env, input_class, "onInput", "(Ljava/lang/String;)Ljava/lang/String;") : NULL;
    if (input_callback != NULL && input_method == NULL) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (callback_global != NULL) (*env)->DeleteGlobalRef(env, callback_global);
        if (callback_class != NULL) (*env)->DeleteLocalRef(env, callback_class);
        Py_XDECREF(sys); Py_XDECREF(io); Py_XDECREF(string_io); Py_XDECREF(old_stdout); Py_XDECREF(old_stderr);
        if (old_cwd_fd >= 0) { (void)fchdir(old_cwd_fd); close(old_cwd_fd); old_cwd_fd = -1; }
        free(source); free(working_dir); free(filename); free(venv); free(session_id); PyGILState_Release(gil);
        pthread_mutex_unlock(&g_exec_mutex);
        throw_runtime(env, "Invalid native input callback"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    jobject input_global = input_callback != NULL ? (*env)->NewGlobalRef(env, input_callback) : NULL;
    if (input_callback != NULL && input_global == NULL) {
        if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
        if (callback_global != NULL) (*env)->DeleteGlobalRef(env, callback_global);
        if (callback_class != NULL) (*env)->DeleteLocalRef(env, callback_class);
        if (input_class != NULL) (*env)->DeleteLocalRef(env, input_class);
        Py_XDECREF(sys); Py_XDECREF(io); Py_XDECREF(string_io); Py_XDECREF(old_stdout); Py_XDECREF(old_stderr);
        if (old_cwd_fd >= 0) { (void)fchdir(old_cwd_fd); close(old_cwd_fd); old_cwd_fd = -1; }
        free(source); free(working_dir); free(filename); free(venv); free(session_id);
        PyGILState_Release(gil); pthread_mutex_unlock(&g_exec_mutex);
        throw_runtime(env, "Could not retain the native input callback"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    g_output_last_flush_ns = monotonic_time_ns();
    g_output_env = env;
    g_output_callback = callback_global;
    g_output_method = callback_method;
    g_output_buffer = string_io;
    g_input_callback = input_global;
    g_input_method = input_method;

    PyObject *sys_path = PyObject_GetAttrString(sys, "path");
    PyObject *original_sys_path = sys_path ? PySequence_List(sys_path) : NULL;
    if (sys_path == NULL || original_sys_path == NULL) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_RuntimeError, "Could not snapshot sys.path");
        Py_XDECREF(sys_path); Py_XDECREF(original_sys_path);
        g_output_env = NULL; g_output_callback = NULL; g_output_method = NULL; g_output_buffer = NULL;
        g_input_callback = NULL; g_input_method = NULL;
        if (callback_global != NULL) (*env)->DeleteGlobalRef(env, callback_global);
        if (input_global != NULL) (*env)->DeleteGlobalRef(env, input_global);
        if (callback_class != NULL) (*env)->DeleteLocalRef(env, callback_class);
        if (input_class != NULL) (*env)->DeleteLocalRef(env, input_class);
        Py_XDECREF(sys); Py_XDECREF(io); Py_XDECREF(string_io); Py_XDECREF(old_stdout); Py_XDECREF(old_stderr);
        if (old_cwd_fd >= 0) { (void)fchdir(old_cwd_fd); close(old_cwd_fd); old_cwd_fd = -1; }
        free(source); free(working_dir); free(filename); free(venv); free(session_id);
        PyGILState_Release(gil); pthread_mutex_unlock(&g_exec_mutex);
        throw_python_error(env, "Could not preserve Python import paths"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    int path_setup_failed = 0;
    if (venv && venv[0] != '\0') {
        /* Derive the ABI directory from the loaded interpreter. Never pin a
         * project environment to the CPython minor version used at build time. */
        int python_major = 0;
        int python_minor = 0;
        const char *python_version = Py_GetVersion();
        char site_suffix[128];
        int suffix_length = -1;
        if (python_version != NULL &&
            sscanf(python_version, "%d.%d", &python_major, &python_minor) == 2 &&
            python_major > 0 && python_minor >= 0) {
            suffix_length = snprintf(site_suffix, sizeof(site_suffix),
                                     "/lib/python%d.%d/site-packages", python_major, python_minor);
        }
        if (python_version == NULL || suffix_length < 0 || suffix_length >= (int)sizeof(site_suffix)) {
            PyErr_SetString(PyExc_RuntimeError, "Could not resolve the selected CPython site-packages ABI path");
            path_setup_failed = 1;
        }
        char *site_path = !path_setup_failed ? append_path_suffix(venv, site_suffix) : NULL;
        PyObject *site_obj = site_path != NULL ? PyUnicode_DecodeFSDefault(site_path) : NULL;
        free(site_path);
        if (!path_setup_failed && (site_obj == NULL || PyList_Insert(sys_path, 0, site_obj) != 0)) {
            path_setup_failed = 1;
        }
        Py_XDECREF(site_obj);
    }

    /* Match script execution import semantics: script directory first, then project root. */
    char *script_dir = directory_from_filename(filename, working_dir);
    PyObject *project_obj = !path_setup_failed ? PyUnicode_DecodeFSDefault(working_dir) : NULL;
    PyObject *script_obj = (!path_setup_failed && script_dir != NULL)
            ? PyUnicode_DecodeFSDefault(script_dir) : NULL;
    free(script_dir);
    if (!path_setup_failed && (project_obj == NULL || script_obj == NULL)) path_setup_failed = 1;
    if (!path_setup_failed && PyList_Insert(sys_path, 0, project_obj) != 0) path_setup_failed = 1;
    if (!path_setup_failed && PyList_Insert(sys_path, 0, script_obj) != 0) path_setup_failed = 1;
    Py_XDECREF(project_obj);
    Py_XDECREF(script_obj);

    if (path_setup_failed) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_RuntimeError, "Could not configure project import paths");
        (void)restore_sys_path(sys, sys_path, original_sys_path);
        Py_DECREF(original_sys_path); Py_DECREF(sys_path);
        g_output_env = NULL; g_output_callback = NULL; g_output_method = NULL; g_output_buffer = NULL;
        g_input_callback = NULL; g_input_method = NULL;
        if (callback_global != NULL) (*env)->DeleteGlobalRef(env, callback_global);
        if (input_global != NULL) (*env)->DeleteGlobalRef(env, input_global);
        if (callback_class != NULL) (*env)->DeleteLocalRef(env, callback_class);
        if (input_class != NULL) (*env)->DeleteLocalRef(env, input_class);
        Py_DECREF(old_stdout); Py_DECREF(old_stderr); Py_DECREF(string_io); Py_DECREF(io); Py_DECREF(sys);
        if (old_cwd_fd >= 0) { (void)fchdir(old_cwd_fd); close(old_cwd_fd); }
        free(source); free(working_dir); free(filename); free(venv); free(session_id);
        PyGILState_Release(gil); pthread_mutex_unlock(&g_exec_mutex);
        throw_python_error(env, "Could not configure project import paths"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    if (!terminal_mode && (PyObject_SetAttrString(sys, "stdout", string_io) != 0 ||
        PyObject_SetAttrString(sys, "stderr", string_io) != 0)) {
        PyErr_Clear();
        (void)PyObject_SetAttrString(sys, "stdout", old_stdout);
        (void)PyObject_SetAttrString(sys, "stderr", old_stderr);
        (void)restore_sys_path(sys, sys_path, original_sys_path);
        Py_DECREF(original_sys_path); Py_DECREF(sys_path);
        g_output_env = NULL; g_output_callback = NULL; g_output_method = NULL; g_output_buffer = NULL;
        g_input_callback = NULL; g_input_method = NULL;
        if (callback_global != NULL) (*env)->DeleteGlobalRef(env, callback_global);
        if (input_global != NULL) (*env)->DeleteGlobalRef(env, input_global);
        if (callback_class != NULL) (*env)->DeleteLocalRef(env, callback_class);
        if (input_class != NULL) (*env)->DeleteLocalRef(env, input_class);
        Py_DECREF(old_stdout); Py_DECREF(old_stderr); Py_DECREF(string_io); Py_DECREF(io); Py_DECREF(sys);
        if (old_cwd_fd >= 0) { (void)fchdir(old_cwd_fd); close(old_cwd_fd); old_cwd_fd = -1; }
        free(source); free(working_dir); free(filename); free(venv); free(session_id);
        PyGILState_Release(gil); pthread_mutex_unlock(&g_exec_mutex);
        throw_runtime(env, "Could not redirect Python output streams"); if (terminal_slave_fd >= 0) close((int)terminal_slave_fd); return NULL;
    }
    /* Normal script calls receive a fresh namespace. Notebook calls address a
     * retained dictionary by session id so names survive from cell to cell. */
    int persistent_session = session_id[0] != '\0';
    PyObject *session_key = persistent_session ? PyUnicode_DecodeFSDefault(session_id) : NULL;
    if (persistent_session && session_key == NULL) {
        PyErr_SetString(PyExc_RuntimeError, "Could not encode notebook session id");
    }
    if (persistent_session && g_notebook_sessions == NULL && !PyErr_Occurred())
        g_notebook_sessions = PyDict_New();
    PyObject *globals = NULL;
    int globals_is_new = 1;
    if (persistent_session && g_notebook_sessions != NULL && session_key != NULL) {
        globals = PyDict_GetItemWithError(g_notebook_sessions, session_key); /* borrowed */
        if (globals != NULL) {
            Py_INCREF(globals);
            globals_is_new = 0;
        } else if (!PyErr_Occurred()) {
            globals = PyDict_New();
        }
    } else if (!persistent_session) {
        globals = PyDict_New();
    }
    int globals_setup_ok = globals != NULL && !PyErr_Occurred();
    if (globals_setup_ok && globals_is_new) {
        PyObject *builtins = PyDict_Copy(PyEval_GetBuiltins());
        PyObject *input_fn = builtins != NULL
                ? PyCFunction_NewEx(terminal_mode ? &pyspace_terminal_input_method : &pyspace_input_method, NULL, NULL)
                : NULL;
        PyObject *native_input_state_fn = (builtins != NULL && terminal_mode)
                ? PyCFunction_NewEx(&pyspace_native_input_state_method, NULL, NULL) : NULL;
        PyObject *name = PyUnicode_FromString("__main__");
        PyObject *file = PyUnicode_DecodeFSDefault(filename);
        if (builtins == NULL || input_fn == NULL || name == NULL || file == NULL ||
            (terminal_mode && native_input_state_fn == NULL))
            globals_setup_ok = 0;
        if (globals_setup_ok && PyDict_SetItemString(builtins, "input", input_fn) != 0)
            globals_setup_ok = 0;
        if (globals_setup_ok && terminal_mode &&
            PyDict_SetItemString(builtins, "__pyspace_native_input_state", native_input_state_fn) != 0)
            globals_setup_ok = 0;
        if (globals_setup_ok && PyDict_SetItemString(globals, "__builtins__", builtins) != 0)
            globals_setup_ok = 0;
        if (globals_setup_ok && PyDict_SetItemString(globals, "__name__", name) != 0)
            globals_setup_ok = 0;
        if (globals_setup_ok && PyDict_SetItemString(globals, "__file__", file) != 0)
            globals_setup_ok = 0;
        /* Match ordinary top-level script execution. */
        if (globals_setup_ok && PyDict_SetItemString(globals, "__package__", Py_None) != 0) globals_setup_ok = 0;
        if (globals_setup_ok && PyDict_SetItemString(globals, "__spec__", Py_None) != 0) globals_setup_ok = 0;
        if (globals_setup_ok && PyDict_SetItemString(globals, "__loader__", Py_None) != 0) globals_setup_ok = 0;
        if (globals_setup_ok && PyDict_SetItemString(globals, "__cached__", Py_None) != 0) globals_setup_ok = 0;
        if (globals_setup_ok && PyDict_SetItemString(globals, "__doc__", Py_None) != 0) globals_setup_ok = 0;
        Py_XDECREF(file); Py_XDECREF(name); Py_XDECREF(input_fn);
        Py_XDECREF(native_input_state_fn); Py_XDECREF(builtins);
    } else if (globals_setup_ok) {
        PyObject *file = PyUnicode_DecodeFSDefault(filename);
        if (file == NULL || PyDict_SetItemString(globals, "__file__", file) != 0)
            globals_setup_ok = 0;
        Py_XDECREF(file);
    }
    if (globals_setup_ok && persistent_session && globals_is_new) {
        if (PyDict_SetItem(g_notebook_sessions, session_key, globals) != 0)
            globals_setup_ok = 0;
    }
    Py_XDECREF(session_key);
    if (!globals_setup_ok && !PyErr_Occurred())
        PyErr_SetString(PyExc_RuntimeError, "Could not initialize the Python execution namespace");

    /* Present the executed file as argv[0], matching direct script execution.
     * Preserve the original list object because other modules may retain it. */
    PyObject *old_argv = PyObject_GetAttrString(sys, "argv");
    PyObject *script_argv = PyList_New(1);
    PyObject *argv0 = PyUnicode_DecodeFSDefault(filename);
    int argv_installed = 0;
    if (old_argv == NULL || script_argv == NULL || argv0 == NULL) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_RuntimeError, "Could not prepare sys.argv");
    } else {
        PyList_SET_ITEM(script_argv, 0, argv0);
        argv0 = NULL; /* ownership transferred to script_argv */
        if (PyObject_SetAttrString(sys, "argv", script_argv) == 0) argv_installed = 1;
    }
    Py_XDECREF(argv0);

    PyObject *code = (globals_setup_ok && argv_installed)
            ? Py_CompileString(source, filename, Py_file_input) : NULL;
    if (terminal_mode) {
        old_stdin = PyObject_GetAttrString(sys, "stdin");
        terminal_stdin = create_terminal_stream((int)terminal_slave_fd, "<pyspace-pty-stdin>", "r");
        terminal_stdout = create_terminal_stream((int)terminal_slave_fd, "<pyspace-pty-stdout>", "w");
        terminal_stderr = create_terminal_stream((int)terminal_slave_fd, "<pyspace-pty-stderr>", "w");
        int streams_ready = old_stdin != NULL && terminal_stdin != NULL &&
                terminal_stdout != NULL && terminal_stderr != NULL;
        if (streams_ready) {
            int attach_status = attach_terminal_stdin((int)terminal_slave_fd, &saved_stdin, &saved_stdin_flags);
            terminal_slave_fd = -1; /* attach helper consumes the descriptor on every path */
            if (attach_status == 0) {
                stdin_redirected = 1;
                if (PyObject_SetAttrString(sys, "stdin", terminal_stdin) == 0 &&
                    PyObject_SetAttrString(sys, "stdout", terminal_stdout) == 0 &&
                    PyObject_SetAttrString(sys, "stderr", terminal_stderr) == 0) {
                    terminal_streams_installed = 1;
                    if (pyspace_input_broker_begin_session(terminal_stdout) != 0) {
                        terminal_streams_installed = 0;
                        PyErr_SetString(PyExc_RuntimeError, "Could not initialize native input broker");
                    }
                }
            }
        } else if (terminal_slave_fd >= 0) {
            close((int)terminal_slave_fd);
            terminal_slave_fd = -1;
        }
        if (!terminal_streams_installed) {
            if (PyErr_Occurred()) PyErr_Clear();
            if (old_stdin != NULL) (void)PyObject_SetAttrString(sys, "stdin", old_stdin);
            (void)PyObject_SetAttrString(sys, "stdout", old_stdout);
            (void)PyObject_SetAttrString(sys, "stderr", old_stderr);
            if (PyErr_Occurred()) PyErr_Clear();
            PyErr_SetString(PyExc_OSError, "Could not attach CPython standard streams to the terminal PTY");
            Py_XDECREF(code);
            code = NULL;
        }
    }
    /* Install the execution trace only while evaluating successfully compiled
     * user code. If compilation or namespace setup fails, PyErr_Print() below
     * may execute Python while formatting the exception; tracing that cleanup
     * path can replace the original syntax/setup error with a cancellation
     * KeyboardInterrupt and misreport where execution failed. */
    PyObject *result = NULL;
    if (terminal_mode && terminal_streams_installed) g_terminal_streams_active = 1;
    if (code != NULL && globals_setup_ok && argv_installed && (!terminal_mode || terminal_streams_installed)) {
        PyEval_SetTrace(pyspace_execution_trace, NULL);
        result = PyEval_EvalCode(code, globals, globals);
        PyEval_SetTrace(NULL, NULL);
    }
    g_terminal_streams_active = 0;
    pyspace_input_broker_end_session();
    int exit_code = result ? 0 : 1;
    if (!result) PyErr_Print();
    /* Restore sys.argv even if user code replaced the attribute or mutated
     * the temporary list. Reattach the original object, not a copy. */
    if (argv_installed && old_argv != NULL &&
        PyObject_SetAttrString(sys, "argv", old_argv) != 0) {
        record_cleanup_error(string_io, "\n[PySpace] Warning: could not restore sys.argv.\n");
        exit_code = 1;
    }
    Py_XDECREF(old_argv);
    Py_XDECREF(script_argv);
    flush_native_output(1);
    Py_XDECREF(result); Py_XDECREF(code); Py_XDECREF(globals);

    /* Flush and restore the per-run PTY streams before releasing their file
     * objects. The host process's descriptors 0/1/2 were never modified. */
    if (terminal_streams_installed) {
        PyObject *flushed = PyObject_CallMethod(terminal_stdout, "flush", NULL);
        if (flushed == NULL) PyErr_Clear(); else Py_DECREF(flushed);
        flushed = PyObject_CallMethod(terminal_stderr, "flush", NULL);
        if (flushed == NULL) PyErr_Clear(); else Py_DECREF(flushed);
        int streams_restore_failed = 0;
        if (PyObject_SetAttrString(sys, "stdin", old_stdin) != 0) streams_restore_failed = 1;
        if (PyObject_SetAttrString(sys, "stdout", old_stdout) != 0) streams_restore_failed = 1;
        if (PyObject_SetAttrString(sys, "stderr", old_stderr) != 0) streams_restore_failed = 1;
        if (streams_restore_failed) {
            record_cleanup_error(string_io, "\n[PySpace] Error: could not restore Python standard streams.\n");
            exit_code = 1;
        }
        terminal_streams_installed = 0;
    }
    if (stdin_redirected) {
        if (restore_terminal_stdin(saved_stdin, saved_stdin_flags) != 0) {
            record_cleanup_error(string_io, "\n[PySpace] Error: could not restore process stdin descriptor.\n");
            exit_code = 1;
        }
        stdin_redirected = 0;
    }
    Py_XDECREF(terminal_stdin); Py_XDECREF(terminal_stdout); Py_XDECREF(terminal_stderr);
    Py_XDECREF(old_stdin);

    /* These objects are process-global. Check every restoration rather than
     * silently allowing one script to affect the next execution. */
    int cleanup_failed = 0;
    if (PyObject_SetAttrString(sys, "stdout", old_stdout) != 0) {
        record_cleanup_error(string_io, "\n[PySpace] Error: could not restore sys.stdout.\n");
        cleanup_failed = 1;
    }
    if (PyObject_SetAttrString(sys, "stderr", old_stderr) != 0) {
        record_cleanup_error(string_io, "\n[PySpace] Error: could not restore sys.stderr.\n");
        cleanup_failed = 1;
    }
    if (original_sys_path && restore_sys_path(sys, sys_path, original_sys_path) != 0) {
        record_cleanup_error(string_io, "\n[PySpace] Error: could not restore sys.path.\n");
        cleanup_failed = 1;
    }
    Py_XDECREF(original_sys_path); Py_XDECREF(sys_path);
    if (old_cwd_fd >= 0) {
        if (fchdir(old_cwd_fd) != 0) {
            record_cleanup_error(string_io, "\n[PySpace] Error: could not restore the process working directory.\n");
            cleanup_failed = 1;
        }
        close(old_cwd_fd);
        old_cwd_fd = -1;
    }
    if (cleanup_failed) exit_code = 1;
    flush_native_output(1);
    PyObject *captured = PyObject_CallMethod(string_io, "getvalue", NULL);
    if (captured == NULL || !PyUnicode_Check(captured)) {
        /* Do not silently report a successful run if the final capture could
         * not be read. The diagnostic is itself represented as Python Unicode. */
        PyErr_Clear();
        exit_code = 1;
        Py_XDECREF(captured);
        captured = PyUnicode_FromString("\n[PySpace] Failed to collect captured output.\n");
    }
    PyObject *header = PyUnicode_FromFormat("[PYSPACE-EXIT:%d]\n", exit_code);
    /* Concatenate Unicode objects directly. A UTF-8 C-string round trip would
     * truncate valid Python output at an embedded NUL and can fail for text
     * that is not representable by the strict UTF-8 encoder. */
    PyObject *combined = (header != NULL && captured != NULL)
            ? PyUnicode_Concat(header, captured) : NULL;
    jstring returned = combined != NULL ? jstring_from_python_unicode(env, combined) : NULL;
    Py_XDECREF(combined); Py_XDECREF(header); Py_XDECREF(captured);
    g_output_env = NULL;
    g_output_callback = NULL;
    g_output_method = NULL;
    g_output_buffer = NULL;
    g_input_callback = NULL;
    g_input_method = NULL;
    if (callback_global != NULL) (*env)->DeleteGlobalRef(env, callback_global);
    if (input_global != NULL) (*env)->DeleteGlobalRef(env, input_global);
    if (callback_class != NULL) (*env)->DeleteLocalRef(env, callback_class);
    if (input_class != NULL) (*env)->DeleteLocalRef(env, input_class);
    Py_DECREF(old_stdout); Py_DECREF(old_stderr); Py_DECREF(string_io); Py_DECREF(io); Py_DECREF(sys);
    free(source); free(working_dir); free(filename); free(venv); free(session_id);
    if (!returned && !(*env)->ExceptionCheck(env)) throw_python_error(env, "Could not return Python output");
    PyGILState_Release(gil);
    pthread_mutex_unlock(&g_exec_mutex);
    return returned;
}

/* Drop one notebook namespace. Safe to call repeatedly. */
JNIEXPORT void JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativeReleaseNotebookSession(
        JNIEnv *env, jobject thiz, jstring session_value) {
    (void)thiz;
    if (!g_initialized) return;
    char *session_id = copy_jstring(env, session_value);
    if (session_id == NULL) return;
    pthread_mutex_lock(&g_exec_mutex);
    PyGILState_STATE gil = PyGILState_Ensure();
    if (g_notebook_sessions != NULL && session_id[0] != '\0') {
        PyObject *key = PyUnicode_DecodeFSDefault(session_id);
        if (key != NULL) {
            if (PyDict_DelItem(g_notebook_sessions, key) != 0) PyErr_Clear();
            Py_DECREF(key);
        } else {
            PyErr_Clear();
        }
    }
    PyGILState_Release(gil);
    pthread_mutex_unlock(&g_exec_mutex);
    free(session_id);
}

/* Create an embedded project environment. The Android CPython distribution
 * has no standalone bin/python executable, so this is deliberately not
 * advertised as a shell-activatable PEP 405 venv. */
JNIEXPORT jstring JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativeCreateVirtualEnv(
        JNIEnv *env, jobject thiz, jstring path_value) {
    (void)thiz;
    if (!g_initialized) { throw_runtime(env, "Python runtime is not initialized"); return NULL; }
    char *path = copy_jstring(env, path_value);
    if (!path) { throw_runtime(env, "Invalid virtual environment path"); return NULL; }
    pthread_mutex_lock(&g_exec_mutex);
    PyGILState_STATE gil = PyGILState_Ensure();
    PyObject *globals = PyDict_New();
    PyObject *path_obj = PyUnicode_DecodeFSDefault(path);
    int setup_ok = globals != NULL && path_obj != NULL &&
            PyDict_SetItemString(globals, "_pyspace_venv_root", path_obj) == 0;
    const char *script =
        "import os, sys, tempfile\n"
        "root = os.path.abspath(_pyspace_venv_root)\n"
        "site_relative = os.path.join('lib', 'python' + str(sys.version_info[0]) + '.' + str(sys.version_info[1]), 'site-packages')\n"
        "site = os.path.join(root, site_relative)\n"
        "os.makedirs(site, exist_ok=True)\n"
        "cfg = ('home = ' + sys.prefix + '\\n' +\n"
        "       'include-system-site-packages = false\\n' +\n"
        "       'version = ' + '.'.join(map(str, sys.version_info[:3])) + '\\n' +\n"
        "       'implementation = CPython\\n' +\n"
        "       'pyspace-embedded = true\\n')\n"
        "site_marker = site_relative.replace(os.sep, '/') + '\\n'\n"
        "pending = []\n"
        "backups = []\n"
        "installed = []\n"
        "def sync_directory():\n"
        "    flags = os.O_RDONLY | getattr(os, 'O_DIRECTORY', 0)\n"
        "    directory_fd = os.open(root, flags)\n"
        "    try: os.fsync(directory_fd)\n"
        "    finally: os.close(directory_fd)\n"
        "try:\n"
        "    for target, content in ((os.path.join(root, 'pyvenv.cfg'), cfg),\n"
        "                            (os.path.join(root, '.pyspace-site-packages'), site_marker)):\n"
        "        fd, temporary = tempfile.mkstemp(prefix='.pyspace-env-new-', dir=root)\n"
        "        pending.append((temporary, target))\n"
        "        with os.fdopen(fd, 'w', encoding='utf-8', newline='\\n') as stream:\n"
        "            stream.write(content)\n"
        "            stream.flush()\n"
        "            os.fsync(stream.fileno())\n"
        "    for temporary, target in pending:\n"
        "        if os.path.exists(target):\n"
        "            backup_fd, backup = tempfile.mkstemp(prefix='.pyspace-env-old-', dir=root)\n"
        "            os.close(backup_fd)\n"
        "            os.unlink(backup)\n"
        "            os.replace(target, backup)\n"
        "            backups.append((target, backup))\n"
        "        os.replace(temporary, target)\n"
        "        installed.append(target)\n"
        "    sync_directory()\n"
        "except BaseException as original_error:\n"
        "    rollback_errors = []\n"
        "    for target in reversed(installed):\n"
        "        try: os.unlink(target)\n"
        "        except FileNotFoundError: pass\n"
        "        except OSError as error: rollback_errors.append(error)\n"
        "    for target, backup in reversed(backups):\n"
        "        try:\n"
        "            if os.path.exists(backup): os.replace(backup, target)\n"
        "        except OSError as error:\n"
        "            # Keep the backup file: deleting it could destroy the only\n"
        "            # remaining copy of the user's previous metadata.\n"
        "            rollback_errors.append(error)\n"
        "    for temporary, _ in pending:\n"
        "        try: os.unlink(temporary)\n"
        "        except FileNotFoundError: pass\n"
        "        except OSError as error: rollback_errors.append(error)\n"
        "    try: sync_directory()\n"
        "    except OSError as error: rollback_errors.append(error)\n"
        "    if rollback_errors:\n"
        "        raise RuntimeError('Environment metadata update failed and rollback was incomplete; previous metadata backups were preserved where possible: ' + '; '.join(map(str, rollback_errors))) from original_error\n"
        "    raise\n"
        "else:\n"
        "    for _, backup in backups:\n"
        "        try: os.unlink(backup)\n"
        "        except OSError: pass\n"
        "    try: sync_directory()\n"
        "    except OSError: pass\n";
    PyObject *result = setup_ok ? PyRun_String(script, Py_file_input, globals, globals) : NULL;
    jstring returned = NULL;
    if (!result) {
        if (!PyErr_Occurred()) PyErr_SetString(PyExc_RuntimeError, "Could not prepare virtual environment metadata");
        throw_python_error(env, "Could not create the project virtual environment");
    } else {
        returned = jstring_from_utf8(env, "VENV-CREATED");
        Py_DECREF(result);
        if (returned == NULL && !(*env)->ExceptionCheck(env)) {
            throw_python_error(env, "Could not return virtual environment status");
        }
    }
    Py_XDECREF(path_obj); Py_XDECREF(globals);
    free(path); PyGILState_Release(gil);
    pthread_mutex_unlock(&g_exec_mutex);
    return returned;
}


JNIEXPORT void JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativePrepareExecution(
        JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    /* Clear the sticky bit first, then snapshot the generation. A concurrent
     * cancel either leaves the sticky bit set or changes the generation after
     * the snapshot, so it cannot be erased by nativeExecuteSource startup. */
    pyspace_execution_cancel_prepare(&g_execution_cancel);
}

JNIEXPORT void JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativeCancelExecution(
        JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    pyspace_execution_cancel_request(&g_execution_cancel);
}


JNIEXPORT jboolean JNICALL
Java_com_codespace_ide_runtime_PythonRuntimeNative_nativeIsCancellationRequested(
        JNIEnv *env, jobject thiz) {
    (void)env; (void)thiz;
    return pyspace_cancellation_requested() ? JNI_TRUE : JNI_FALSE;
}
