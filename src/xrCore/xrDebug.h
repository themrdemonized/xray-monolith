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

	// Unattended mode, for AI harnesses and other automated runs: start the game with -unattended
	// (on the command line or in commandline.txt) and no failure waits for a person. Instead of a
	// message box, or the in-game Lua error dialog, the engine logs the error and the call stack,
	// writes crash_report.txt next to the log file and exits with one of these codes.
	// The report belongs to the log folder, not to one process: runs that share a log folder must not
	// overlap. The report holds the process id, to check that it is the run's own.
	enum EUnattendedExitCode
	{
		UNATTENDED_EXIT_FATAL_ERROR = 101,   // R_ASSERT, VERIFY, FATAL, Lua errors, CRT error handlers, out of memory
		UNATTENDED_EXIT_CHECK_OR_EXIT = 102, // CHECK_OR_EXIT: a file that can't be opened, a shader that doesn't compile
		UNATTENDED_EXIT_GRAPHICS_INIT = 103, // the graphics device could not be created
		UNATTENDED_EXIT_SAVE_NOT_FOUND = 104, // the save to load doesn't exist (-start, "load", "load_last_save")
		// An unhandled SEH exception exits with its own code, e.g. 0xC0000005 for an access violation.
	};

	static bool unattended();
	// Where the crash report goes: next to the log file once it is open, else the working directory.
	static LPCSTR unattended_report_path();
	// Called once the log file is open: logs that the mode is on and moves an old report aside.
	static void unattended_startup();
	// Logs the message and the call stack, writes the crash report and ends the process.
	static __declspec(noreturn) void unattended_exit(const char* kind, const char* message, int exit_code);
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
