#ifndef xrDebugH
#define xrDebugH
#pragma once

typedef void crashhandler(void);
typedef void on_dialog(bool before);

class XRCORE_API xrDebug
{
private:
    crashhandler* handler;
    on_dialog* m_on_dialog;

public:
    void _initialize(const bool& dedicated);
    void _destroy();

public:
    crashhandler* get_crashhandler()
    {
        return handler;
    };

    void set_crashhandler(crashhandler* _handler)
    {
        handler = _handler;
    };

    on_dialog* get_on_dialog()
    {
        return m_on_dialog;
    }

    void set_on_dialog(on_dialog* on_dialog)
    {
        m_on_dialog = on_dialog;
    }

    LPCSTR error2string(long code);

    void gather_info(const char* expression, const char* description, const char* argument0, const char* argument1,
                     const char* file, int line, const char* function, LPSTR assertion_info,
                     unsigned int assertion_info_size);

    template <int count>
    inline void gather_info(const char* expression, const char* description, const char* argument0,
                            const char* argument1, const char* file, int line, const char* function,
                            char (&assertion_info)[count])
    {
        gather_info(expression, description, argument0, argument1, file, line, function, assertion_info, count);
    }

    void fail(const char* e1, const char* file, int line, const char* function, bool& ignore_always);
    void fail(const char* e1, const std::string& e2, const char* file, int line, const char* function,
              bool& ignore_always);
    void fail(const char* e1, const char* e2, const char* file, int line, const char* function, bool& ignore_always);
    void fail(const char* e1, const char* e2, const char* e3, const char* file, int line, const char* function,
              bool& ignore_always);
    void fail(const char* e1, const char* e2, const char* e3, const char* e4, const char* file, int line,
              const char* function, bool& ignore_always);
    //AVO: print, dont crash
    void soft_fail(LPCSTR e1, LPCSTR file, int line, LPCSTR function);
    void soft_fail(LPCSTR e1, const std::string& e2, LPCSTR file, int line, LPCSTR function);
    void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR file, int line, LPCSTR function);
    void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR file, int line, LPCSTR function);
    void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR file, int line, LPCSTR function);
    void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR e5, LPCSTR file, int line, LPCSTR function);
    //-AVO
    void error(long code, const char* e1, const char* file, int line, const char* function, bool& ignore_always);
    void error(long code, const char* e1, const char* e2, const char* file, int line, const char* function,
               bool& ignore_always);
    void _cdecl fatal(const char* file, int line, const char* function, const char* F, ...);
    void backend(const char* reason, const char* expression, const char* argument0, const char* argument1,
                 const char* file, int line, const char* function, bool& ignore_always);
    void do_exit(const std::string& message);

    // -unattended (automated runs): a failure is logged as usual (as far as the log can be
    // written), then the process exits with one of these codes instead of waiting on a dialog.
    // An unhandled SEH exception exits with its own exception code (e.g. 0xC0000005).
    // The game window also opens without taking the focus: CRenderDevice::unattended_background.
    enum EUnattendedExitCode
    {
        UNATTENDED_EXIT_FATAL_ERROR = 101,   // R_ASSERT, FATAL, R_CHK, Lua errors, CRT handlers, graphics
                                             // device creation; VERIFY only in builds where it is fatal
        UNATTENDED_EXIT_CHECK_OR_EXIT = 102, // CHECK_OR_EXIT
    };
    static bool unattended();
    // Reads -unattended from the command line, and from commandline.txt once Core.Params holds it.
    // Called at startup, where it may allocate: the failure handlers only read the result.
    static void detect_unattended();
    // Flushes the log and ends the process with exit_code.
    static __declspec(noreturn) void unattended_exit(int exit_code);
};

// warning
// this function can be used for debug purposes only
IC std::string __cdecl make_string(LPCSTR format, ...)
{
    va_list args;
    va_start(args, format);

    char temp[4096];
    vsprintf(temp, format, args);

    return std::string(temp);
}

extern XRCORE_API xrDebug Debug;

XRCORE_API void LogStackTrace(LPCSTR header);

#include "xrDebug_macros.h"

#endif // xrDebugH
