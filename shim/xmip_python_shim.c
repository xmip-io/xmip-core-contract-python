/*
 * The shim that makes a Python contract a loadable Xmip module.
 *
 * The C entrypoint, contract table and lifecycle live here, as in the C
 * contract; the judgement is forwarded to the xmip_contract module through
 * the CPython API. The interpreter is embedded in-process (owner, 2026-09-07):
 * initialized at `start` if nothing else in the process has, with
 * XMIP_PYTHON_PATH, or the current directory, put first on sys.path. Every
 * call attaches a thread state through a view of the main interpreter and
 * releases it (PEP 788, Python 3.15), so a host may validate on any thread.
 *
 * C23 (ISO/IEC 9899:2024) in the part of it MSVC's C compiler takes under
 * /std:clatest: attributes and designated initializers, not nullptr or
 * constexpr. Python 3.15 or newer.
 */

#define PY_SSIZE_T_CLEAN
#include <Python.h>

#include "xmip_module.h"

#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define XMIP_PY_MESSAGE_MAX 512

typedef struct
{
    char *descriptor;
    size_t descriptor_len;
} Contract;

typedef struct
{
    bool started;
    /* The main interpreter, viewed: every call attaches through it. */
    PyInterpreterView *view;
    XmipDiagnostic diagnostic;
    char message[XMIP_PY_MESSAGE_MAX];
    char error[XMIP_PY_MESSAGE_MAX];
    char implied[XMIP_PY_MESSAGE_MAX];
} State;

static XmipStr str_of(const char *text, size_t len)
{
    return (XmipStr){.ptr = (const uint8_t *)text, .len = len};
}

/* A borrowed XmipStr over a null-terminated string. */
static XmipStr literal(const char *text)
{
    return str_of(text, strlen(text));
}

static void fail(State *s, const char *what)
{
    strncpy(s->error, what, XMIP_PY_MESSAGE_MAX - 1);
    s->error[XMIP_PY_MESSAGE_MAX - 1] = '\0';
}

/* This thread attached to the interpreter, or NULL with the error recorded. */
static PyThreadStateToken *attach(State *s)
{
    PyThreadStateToken *token = PyThreadState_EnsureFromView(s->view);
    if (token == NULL)
    {
        fail(s, "the interpreter is finalizing");
    }
    return token;
}

static XmipStatus configure([[maybe_unused]] void *state, [[maybe_unused]] XmipStr toml)
{
    return XMIP_OK;
}

static XmipStatus start(void *state)
{
    State *s = state;
    if (s->started)
    {
        return XMIP_OK;
    }
    if (!Py_IsInitialized())
    {
        Py_InitializeEx(0);
        /* Initializing leaves this thread attached; detached, it is one
         * thread like any other the host calls on. */
        PyEval_SaveThread();
    }
    if (s->view == NULL)
    {
        s->view = PyInterpreterView_FromMain();
        if (s->view == NULL)
        {
            fail(s, "out of memory");
            return XMIP_E_CAPACITY;
        }
    }
    PyThreadStateToken *token = attach(s);
    if (token == NULL)
    {
        return XMIP_E_UNAVAILABLE;
    }
    const char *where = getenv("XMIP_PYTHON_PATH");
    PyObject *sys_path = PySys_GetAttrString("path");
    PyObject *entry = PyUnicode_FromString((where && *where) ? where : ".");
    bool extended = sys_path != NULL && entry != NULL && PyList_Insert(sys_path, 0, entry) == 0;
    Py_XDECREF(entry);
    Py_XDECREF(sys_path);
    if (!extended)
    {
        PyErr_Clear();
    }
    PyThreadState_Release(token);
    if (!extended)
    {
        fail(s, "sys.path could not be extended");
        return XMIP_E_UNAVAILABLE;
    }
    s->started = true;
    return XMIP_OK;
}

static XmipStatus stop([[maybe_unused]] void *state)
{
    return XMIP_OK;
}

static XmipStatus load([[maybe_unused]] void *state, XmipStr descriptor, void **out_contract)
{
    if (out_contract == NULL)
    {
        return XMIP_E_INVALID;
    }
    Contract *contract = calloc(1, sizeof *contract);
    if (contract == NULL)
    {
        return XMIP_E_CAPACITY;
    }
    if (descriptor.len > 0)
    {
        contract->descriptor = malloc(descriptor.len + 1);
        if (contract->descriptor == NULL)
        {
            free(contract);
            return XMIP_E_CAPACITY;
        }
        memcpy(contract->descriptor, descriptor.ptr, descriptor.len);
        contract->descriptor[descriptor.len] = '\0';
        contract->descriptor_len = descriptor.len;
    }
    *out_contract = contract;
    return XMIP_OK;
}

static void release([[maybe_unused]] void *state, void *contract)
{
    Contract *c = contract;
    if (c == NULL)
    {
        return;
    }
    free(c->descriptor);
    free(c);
}

/* Call xmip_contract.<name>(descriptor, argument). Copies a str answer into
 * `into`; returns 1 for a str, 0 for None or empty, -1 on a Python error. */
static int call_contract(State *s, const char *name, const char *descriptor, PyObject *argument,
                         char *into, size_t cap)
{
    PyObject *function = PyImport_ImportModuleAttrString("xmip_contract", name);
    if (function == NULL)
    {
        bool lacking = PyErr_ExceptionMatches(PyExc_AttributeError);
        PyErr_Clear();
        fail(s, lacking ? "the contract module lacks the function"
                        : "xmip_contract is not importable from XMIP_PYTHON_PATH");
        return -1;
    }
    PyObject *answer =
        PyObject_CallFunction(function, "sO", descriptor ? descriptor : "", argument);
    Py_DECREF(function);
    if (answer == NULL)
    {
        PyErr_Clear();
        fail(s, "the contract raised");
        return -1;
    }
    int result = -1;
    if (answer == Py_None)
    {
        result = 0;
    }
    else if (PyUnicode_Check(answer))
    {
        Py_ssize_t len = 0;
        const char *text = PyUnicode_AsUTF8AndSize(answer, &len);
        if (text == NULL)
        {
            PyErr_Clear();
            fail(s, "the answer is not text");
        }
        else
        {
            Py_ssize_t room = (Py_ssize_t)cap - 1;
            snprintf(into, cap, "%.*s", (int)(len < room ? len : room), text);
            result = len > 0 ? 1 : 0;
        }
    }
    else
    {
        fail(s, "the answer is neither text nor None");
    }
    Py_DECREF(answer);
    return result;
}

static XmipStatus validate(void *state, void *contract, const XmipReader *in,
                           const XmipDiagnostic **out, size_t *out_len)
{
    State *s = state;
    Contract *c = contract;
    if (s == NULL || c == NULL || in == NULL || in->read == NULL || out == NULL ||
        out_len == NULL)
    {
        return XMIP_E_INVALID;
    }
    *out = NULL;
    *out_len = 0;
    if (!s->started)
    {
        fail(s, "validate before start");
        return XMIP_E_STATE;
    }
    uint8_t *bytes = NULL;
    size_t len = 0;
    size_t cap = 0;
    for (;;)
    {
        if (cap - len < 4096)
        {
            size_t grown = cap == 0 ? 8192 : cap * 2;
            uint8_t *bigger = realloc(bytes, grown);
            if (bigger == NULL)
            {
                free(bytes);
                return XMIP_E_CAPACITY;
            }
            bytes = bigger;
            cap = grown;
        }
        int64_t got = in->read(in->ctx, bytes + len, cap - len);
        if (got < 0)
        {
            free(bytes);
            return (XmipStatus)got;
        }
        if (got == 0)
        {
            break;
        }
        len += (size_t)got;
    }
    PyThreadStateToken *token = attach(s);
    if (token == NULL)
    {
        free(bytes);
        return XMIP_E_UNAVAILABLE;
    }
    PyObject *data = PyBytes_FromStringAndSize((const char *)bytes, (Py_ssize_t)len);
    free(bytes);
    if (data == NULL)
    {
        PyErr_Clear();
        PyThreadState_Release(token);
        fail(s, "out of memory");
        return XMIP_E_CAPACITY;
    }
    int answered = call_contract(s, "validate", c->descriptor, data, s->message, sizeof s->message);
    Py_DECREF(data);
    PyThreadState_Release(token);
    if (answered < 0)
    {
        return XMIP_E_INTERNAL;
    }
    if (answered == 0)
    {
        return XMIP_OK;
    }
    s->diagnostic = (XmipDiagnostic){
        .code = XMIP_E_CONTRACT,
        .message = literal(s->message),
        .location = literal(""),
        .offset = UINT64_MAX,
    };
    *out = &s->diagnostic;
    *out_len = 1;
    return XMIP_E_CONTRACT;
}

static XmipStatus implies(void *state, void *contract, XmipStr key, XmipStr *out)
{
    State *s = state;
    Contract *c = contract;
    if (s == NULL || c == NULL || out == NULL)
    {
        return XMIP_E_INVALID;
    }
    if (!s->started)
    {
        fail(s, "implies before start");
        return XMIP_E_STATE;
    }
    PyThreadStateToken *token = attach(s);
    if (token == NULL)
    {
        return XMIP_E_UNAVAILABLE;
    }
    PyObject *asked = PyUnicode_FromStringAndSize((const char *)key.ptr, (Py_ssize_t)key.len);
    if (asked == NULL)
    {
        PyErr_Clear();
        PyThreadState_Release(token);
        return XMIP_E_MALFORMED;
    }
    int answered = call_contract(s, "implies", c->descriptor, asked, s->implied, sizeof s->implied);
    Py_DECREF(asked);
    PyThreadState_Release(token);
    if (answered < 0)
    {
        return XMIP_E_INTERNAL;
    }
    if (answered == 0)
    {
        return XMIP_E_NOT_FOUND;
    }
    *out = literal(s->implied);
    return XMIP_OK;
}

static XmipStr last_error(void *state)
{
    State *s = state;
    return literal(s->error);
}

/* The interpreter outlives the module; finalizing it would take every other
 * Python module in the process down with it. */
static void destroy(void *state)
{
    State *s = state;
    if (s->view != NULL)
    {
        PyInterpreterView_Close(s->view);
    }
    free(s);
}

static const XmipContractVtable VTABLE = {
    .header =
        {
            .trait_major = 1u,
            .trait_minor = 0u,
            .configure = configure,
            .start = start,
            .stop = stop,
        },
    .load = load,
    .release = release,
    .validate = validate,
    .implies = implies,
};

XMIP_EXPORT XmipStatus xmip_create_module_v1(const XmipHost *host, XmipModule *out)
{
    if (host == NULL || out == NULL)
    {
        return XMIP_E_INVALID;
    }
    if (host->abi_version != XMIP_ABI_VERSION)
    {
        return XMIP_E_UNSUPPORTED;
    }
    State *state = calloc(1, sizeof *state);
    if (state == NULL)
    {
        return XMIP_E_CAPACITY;
    }
    *out = (XmipModule){
        .descriptor =
            {
                .abi_version = XMIP_ABI_VERSION,
                .provider = literal("core"),
                .module = literal("contract"),
                .standard = literal("python"),
                .trait_major = 1u,
                .trait_minor = 0u,
                .module_major = 0u,
                .module_minor = 1u,
                .module_patch = 0u,
            },
        .state = state,
        .vtable = &VTABLE,
        .last_error = last_error,
        .destroy = destroy,
    };
    return XMIP_OK;
}
