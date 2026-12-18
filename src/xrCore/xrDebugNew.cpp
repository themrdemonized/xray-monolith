#include "stdafx.h"
#pragma hdrstop

#include "xrdebug.h"
#include "os_clipboard.h"

#include <sal.h>
#include <dxerr.h>

#pragma warning(push)
#pragma warning(disable:4995)
#include <malloc.h>
#include <direct.h>
#pragma warning(pop)

#include "../build_config_defines.h"

extern bool shared_str_initialized;

#ifdef __BORLANDC__
# include "d3d9.h"
# include "d3dx9.h"
# include "D3DX_Wrapper.h"
# pragma comment(lib,"EToolsB.lib")
# define DEBUG_INVOKE DebugBreak()
static BOOL bException = TRUE;
# define USE_BUG_TRAP
#else
#ifndef NO_BUG_TRAP
# define USE_BUG_TRAP
#endif //-!NO_BUG_TRAP
# define DEBUG_INVOKE __asm int 3
static BOOL bException = FALSE;
#endif

#ifndef USE_BUG_TRAP
# include <exception>
#endif

#ifndef _M_AMD64
# ifndef __BORLANDC__
# pragma comment(lib,"dxerr.lib")
# endif
#endif

#include <dbghelp.h> // MiniDump flags

#ifdef USE_BUG_TRAP
# include <BugTrap/source/BugTrap.h> // for BugTrap functionality
#ifndef __BORLANDC__
# pragma comment(lib,"BugTrap.lib") // Link to ANSI DLL
#else
# pragma comment(lib,"BugTrapB.lib") // Link to ANSI DLL
#endif
#endif // USE_BUG_TRAP

#include <new.h> // for _set_new_mode
#include <signal.h> // for signals

#ifdef NO_BUG_TRAP //DEBUG
# define USE_OWN_ERROR_MESSAGE_WINDOW
#else
# define USE_OWN_MINI_DUMP
#endif //-NO_BUG_TRAP //DEBUG

XRCORE_API xrDebug Debug;

static bool error_after_dialog = false;

namespace crash_saving
{
    void (*save_impl)() = nullptr;
	BOOL enabled = TRUE;

    void save()
    {
        if (enabled && save_impl != nullptr)
        {
            (*save_impl)();
        }
    }
}

// demonized: print stack trace
#include <Windows.h>
#include "mezz_stringbuffer.h"
#include "../3rd party/stackwalker/include/StackWalker.h"
class xr_StackWalker : public StackWalker {
public:
    xr_StackWalker() : StackWalker(StackWalker::StackWalkOptions::RetrieveSymbol
        | StackWalker::StackWalkOptions::RetrieveLine
        | StackWalker::StackWalkOptions::SymBuildPath
    ) {}
protected:    
    virtual void OnOutput(LPCSTR szText) {
        std::string s = szText;
        std::string sLowered = s;
        toLowerCase(sLowered);
        if (sLowered.find(".dll") != std::string::npos) return;
        if (sLowered.find(".drv") != std::string::npos) return;
        if (sLowered.find("__scrt_common_main_seh") != std::string::npos) return;
        if (s.find("ERROR: SymGetSymFromAddr64") != std::string::npos) return;
        if (s.find("ERROR: SymGetLineFromAddr64") != std::string::npos) return;
        if (sLowered.find("filename not available") != std::string::npos) return;
        if (sLowered.find("function-name not available") != std::string::npos) return;
        trim(s);
        Msg("%s", s.c_str());
    }
};
extern void printLuaStack();
void LogStackTrace(LPCSTR header = nullptr, bool printStack = false)
{
	if (!shared_str_initialized)
		return;

    if (header)
	    Msg("%s", header);

    if (printStack) {
        printLuaStack();
        Msg("\n");
        auto s = xr_StackWalker();
        s.ShowCallstack();
    }
}

// Unattended mode (-unattended), for AI harnesses and other automated runs: no failure waits for a person.
// The failure paths below still log the error and the call stack. Instead of showing a message box they
// then write crash_report.txt next to the log file and end the process with a non-zero exit code
// (xrDebug::EUnattendedExitCode). A watchdog ends the process even when a failure handler hangs, for
// example in the crash save or the stack walk.
namespace unattended_mode
{
	// crash_report_<process id>.txt when the report of an earlier run could not be moved aside.
	static char report_file_name[64] = "crash_report.txt";
	static const char* const report_backup_name = "crash_report.bkp";
	static const DWORD handler_timeout_ms = 120 * 1000;
	static const DWORD watchdog_report_timeout_ms = 10 * 1000;

	static volatile bool enabled = false;
	static volatile LONG report_rotated = 0;
	static string_path report_folder = "";
	static string_path report_path = "";

	// Log lines written while a failure is handled: the error, the call stack and the Lua stack.
	// The buffers are static so the handlers still work on a thread that ran out of stack.
	static char captured_log[64 * 1024] = "";
	static volatile LONG captured_size = 0; // committed: published only after the bytes before it are written
	static volatile LONG capturing = 0;
	static volatile LONG callback_added = 0;

	static char report_text[96 * 1024] = "";
	static char nested_message[512] = "";
	static char watchdog_message[256] = "";
	static char exception_text[256] = "";

	static thread_local int failure_depth = 0;
	static volatile LONG exit_thread = 0;      // the thread that writes the report and ends the process
	static volatile LONG final_exit_code = 0;  // the exit code of that thread's failure, set as it claims the slot
	static volatile LONG watchdog_armed = 0;
	static const char* volatile pending_kind = "";
	static volatile LONG pending_exit_code = xrDebug::UNATTENDED_EXIT_FATAL_ERROR;

	static bool is_space(char c)
	{
		return c == ' ' || c == '\t' || c == '\r' || c == '\n';
	}

	// The next argument of a command line ("quoted" or not): [start, end). Returns where the one after it begins.
	static LPCSTR next_argument(LPCSTR p, LPCSTR& start, LPCSTR& end)
	{
		while (*p && is_space(*p))
			++p;
		if (*p == '"')
		{
			start = ++p;
			while (*p && *p != '"')
				++p;
			end = p;
			if (*p)
				++p;
		}
		else
		{
			start = p;
			while (*p && !is_space(*p))
				++p;
			end = p;
		}
		return p;
	}

	// Whole arguments only, case-insensitive, so "-unattended" matches neither "-unattended_x" nor a folder name.
	static bool has_switch(LPCSTR arguments, LPCSTR name, bool skip_program_name)
	{
		if (!arguments || !name)
			return false;

		const size_t length = strlen(name);
		LPCSTR start, end;
		LPCSTR p = arguments;
		if (skip_program_name)
			p = next_argument(p, start, end);
		while (*p)
		{
			p = next_argument(p, start, end);
			if (size_t(end - start) == length && !_strnicmp(start, name, length))
				return true;
		}
		return false;
	}

	static void resolve_report_path(bool next_to_log = true)
	{
		// Next to the log file, so the log, the minidump and the report end up in one folder.
		report_folder[0] = 0;
		LPCSTR log_path = next_to_log ? (LPCSTR)xrLogger::GetLogPath() : nullptr;
		if (log_path && log_path[0])
			xr_strcpy(report_folder, log_path);

		char* slash = strrchr(report_folder, '\\');
		char* forward_slash = strrchr(report_folder, '/');
		if (!slash || (forward_slash && forward_slash > slash))
			slash = forward_slash;

		if (slash)
			slash[1] = 0;
		else
		{
			// The log file is not open yet (a very early failure): use the working directory.
			report_folder[0] = 0;
			if (GetCurrentDirectoryA((DWORD)sizeof(report_folder), report_folder))
				xr_strcat(report_folder, "\\");
		}

		_snprintf_s(report_path, sizeof(report_path), _TRUNCATE, "%s%s", report_folder, report_file_name);
	}

	// Moves a report an earlier run left at report_path aside (crash_report.bkp), once per process: at startup,
	// or before the first report if the process fails before that. If it can't be moved, this run's report
	// gets a name of its own (crash_report_<process id>.txt). Returns the error of a failed move, else 0.
	static DWORD rotate_old_report()
	{
		if (InterlockedExchange(&report_rotated, 1) != 0)
			return 0;

		resolve_report_path();
		string_path backup;
		_snprintf_s(backup, sizeof(backup), _TRUNCATE, "%s%s", report_folder, report_backup_name);
		if (MoveFileExA(report_path, backup, MOVEFILE_REPLACE_EXISTING))
			return 0;

		const DWORD error = GetLastError();
		if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND)
			return 0;
		_snprintf_s(report_file_name, sizeof(report_file_name), _TRUNCATE, "crash_report_%lu.txt", GetCurrentProcessId());
		resolve_report_path();
		return error;
	}

	static void on_log_line(const char* line)
	{
		if (!capturing || !line)
			return;

		// Keep the first 64 KB: the error and the top of the stacks.
		const LONG used = captured_size;
		const LONG length = (LONG)strlen(line);
		if (used + length + 3 > (LONG)sizeof(captured_log))
			return;

		memcpy(captured_log + used, line, length);
		captured_log[used + length] = '\r';
		captured_log[used + length + 1] = '\n';
		// Publish the new length only now (a full barrier): the report reads only the committed prefix.
		InterlockedExchange(&captured_size, used + length + 2);
	}

	static void begin_capture()
	{
		if (!shared_str_initialized)
			return;

		if (InterlockedExchange(&callback_added, 1) == 0)
			xrLogger::AddLogCallback(&on_log_line);
		InterlockedExchange(&capturing, 1);
	}

	static void end_capture()
	{
		InterlockedExchange(&capturing, 0);
	}

	// True when the whole of report_text is on disk; a partial file is removed.
	static bool write_report_file(LPCSTR path, DWORD length)
	{
		HANDLE file = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS,
								  FILE_ATTRIBUTE_NORMAL, nullptr);
		if (file == INVALID_HANDLE_VALUE)
			return false;

		DWORD written = 0;
		const bool ok = WriteFile(file, report_text, length, &written, nullptr) && written == length &&
			FlushFileBuffers(file);
		CloseHandle(file);
		if (!ok)
			DeleteFileA(path);
		return ok;
	}

	// Returns true when the report was published; report_path then names it. Tries the working
	// directory when the log folder can't be written.
	static bool write_report(LPCSTR kind, LPCSTR message, int exit_code, LPCSTR minidump_path)
	{
		SYSTEMTIME now;
		GetLocalTime(&now);
		LPCSTR log_path = xrLogger::GetLogPath();
		const LONG captured = captured_size;

		_snprintf_s(report_text, sizeof(report_text), _TRUNCATE,
			"X-Ray unattended crash report\r\n"
			"kind: %s\r\n"
			"exit_code: %d (0x%08X)\r\n"
			"time: %04u-%02u-%02u %02u:%02u:%02u\r\n"
			"process_id: %lu\r\n"
			"thread_id: %lu\r\n"
			"log_file: %s\r\n"
			"minidump: %s\r\n"
			"\r\n"
			"=== message ===\r\n"
			"%s\r\n"
			"\r\n"
			"=== log output while handling the failure (error, call stack, Lua stack) ===\r\n"
			"%.*s",
			kind ? kind : "", exit_code, (u32)exit_code,
			(u32)now.wYear, (u32)now.wMonth, (u32)now.wDay, (u32)now.wHour, (u32)now.wMinute, (u32)now.wSecond,
			GetCurrentProcessId(), GetCurrentThreadId(),
			(log_path && log_path[0]) ? log_path : "(not open yet)",
			(minidump_path && minidump_path[0]) ? minidump_path : "(none)",
			message ? message : "",
			(int)captured, captured_log);

		const DWORD length = (DWORD)strlen(report_text);
		rotate_old_report();
		resolve_report_path();
		if (write_report_file(report_path, length))
			return true;

		string_path failed_path;
		xr_strcpy(failed_path, report_path);
		resolve_report_path(false);
		return xr_strcmp(failed_path, report_path) != 0 && write_report_file(report_path, length);
	}

	// Claims the report: the first failure to get here stores its exit code, in the same atomic step.
	// Returns false when another failure (or an earlier one on this thread) claimed it.
	static bool claim_report(int exit_code)
	{
		if (InterlockedCompareExchange(&final_exit_code, exit_code, 0) != 0)
			return false;
		InterlockedExchange(&exit_thread, (LONG)GetCurrentThreadId());
		return true;
	}

	// Ends the process with the exit code of the failure that claimed the report.
	static __declspec(noreturn) void end_process()
	{
		const UINT code = (UINT)final_exit_code;
		TerminateProcess(GetCurrentProcess(), code);
		ExitProcess(code);
	}

	// Writes the report and ends the process. Only the first caller writes a report.
	static void finish(LPCSTR kind, LPCSTR message, int exit_code, LPCSTR minidump_path)
	{
		if (exit_code == 0)
			exit_code = xrDebug::UNATTENDED_EXIT_FATAL_ERROR;

		if (!claim_report(exit_code))
		{
			// A report is already being written. Give it time to finish, unless this thread
			// is the one writing it and failed while doing so.
			if (exit_thread != (LONG)GetCurrentThreadId())
				Sleep(10 * 1000);
			end_process();
		}

		end_capture();
		const bool published = write_report(kind, message, exit_code, minidump_path);

		if (shared_str_initialized)
		{
			if (published)
				Msg("! [unattended] %s: exiting with code %d (0x%08X), crash report: %s", kind ? kind : "", exit_code,
					(u32)exit_code, report_path);
			else
				Msg("! [unattended] %s: exiting with code %d (0x%08X), the crash report could not be written",
					kind ? kind : "", exit_code, (u32)exit_code);
			xrLogger::FlushLog();
		}

		end_process();
	}

	static DWORD WINAPI watchdog_report(LPVOID)
	{
		write_report(pending_kind, watchdog_message, (int)final_exit_code, nullptr);
		return 0;
	}

	static DWORD WINAPI watchdog(LPVOID)
	{
		Sleep(handler_timeout_ms);

		// Still alive: the failure handler hangs. The process ends on this deadline whatever the report
		// does: it is written (what was captured so far) on another thread, which gets a bounded wait.
		// Nothing is logged: the thread that hangs may hold the logger's locks. If another failure already
		// claimed the report, it has had the whole timeout: end the process now, with its exit code.
		const LONG exit_code = pending_exit_code ? pending_exit_code : xrDebug::UNATTENDED_EXIT_FATAL_ERROR;
		if (claim_report(exit_code))
		{
			end_capture();
			_snprintf_s(watchdog_message, sizeof(watchdog_message), _TRUNCATE,
				"The failure handler did not finish within %lu seconds (it hung, for example in the crash save or "
				"the stack walk). The log output below is what was captured before that.", handler_timeout_ms / 1000);
			HANDLE thread = CreateThread(nullptr, 64 * 1024, &watchdog_report, nullptr, 0, nullptr);
			if (thread)
			{
				WaitForSingleObject(thread, watchdog_report_timeout_ms);
				CloseHandle(thread);
			}
		}
		end_process();
		return 0;
	}

	// Called first by every failure path. Returns false when this thread is already handling a
	// failure, i.e. the failure handler itself failed.
	static bool begin_failure(LPCSTR kind, int exit_code)
	{
		if (failure_depth++ > 0)
			return false;

		if (InterlockedExchange(&watchdog_armed, 1) == 0)
		{
			pending_kind = kind;
			pending_exit_code = exit_code;
			HANDLE thread = CreateThread(nullptr, 64 * 1024, &watchdog, nullptr, 0, nullptr);
			if (thread)
				CloseHandle(thread);
			else
				InterlockedExchange(&watchdog_armed, 0); // no watchdog: a later failure tries again
		}

		// From here on every log line goes straight to disk: the process can end at any moment.
		xrLogger::SetImmediateMode(true);
		if (shared_str_initialized)
			Msg("! [unattended] Handling a failure (%s) without dialogs", kind);
		return true;
	}

	// A failure inside a failure handler: report the first failure with what was logged so far.
	static void finish_nested(LPCSTR what)
	{
		_snprintf_s(nested_message, sizeof(nested_message), _TRUNCATE,
			"%s happened while the engine was already handling a failure (%s). "
			"See the log output below; the call stack may be incomplete.", what, (LPCSTR)pending_kind);
		finish(pending_kind, nested_message, (int)pending_exit_code, nullptr);
	}

	static LPCSTR exception_name(DWORD code)
	{
		switch (code)
		{
		case EXCEPTION_ACCESS_VIOLATION: return "access violation";
		case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
		case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer divide by zero";
		case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "float divide by zero";
		case EXCEPTION_FLT_INVALID_OPERATION: return "invalid float operation";
		case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
		case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
		case EXCEPTION_IN_PAGE_ERROR: return "in-page error";
		case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds exceeded";
		case EXCEPTION_DATATYPE_MISALIGNMENT: return "datatype misalignment";
		case EXCEPTION_NONCONTINUABLE_EXCEPTION: return "noncontinuable exception";
		case EXCEPTION_BREAKPOINT: return "breakpoint";
		case 0xC0000374: return "heap corruption";
		case 0xE06D7363: return "unhandled C++ exception";
		default: return "unknown exception";
		}
	}

	static LPCSTR describe_exception(DWORD code, const void* address)
	{
		_snprintf_s(exception_text, sizeof(exception_text), _TRUNCATE,
			"Unhandled exception 0x%08X (%s) at address 0x%p", (u32)code, exception_name(code), address);
		return exception_text;
	}
}

bool xrDebug::unattended()
{
	// Core.Params is the command line followed by the lines of commandline.txt, once xrCore has read it:
	// look at the arguments after the program name, and at the commandline.txt part on its own.
	if (!unattended_mode::enabled)
	{
		LPCSTR command_line = GetCommandLineA();
		const size_t command_line_length = xr_strlen(command_line);
		if (unattended_mode::has_switch(command_line, "-unattended", true) ||
			(Core.Params && xr_strlen(Core.Params) > command_line_length &&
				unattended_mode::has_switch(Core.Params + command_line_length, "-unattended", false)))
			unattended_mode::enabled = true;
	}

	return unattended_mode::enabled;
}

LPCSTR xrDebug::unattended_report_path()
{
	unattended_mode::resolve_report_path();
	return unattended_mode::report_path;
}

void xrDebug::unattended_startup()
{
	if (!unattended())
		return;

	// No Windows error dialogs either (Windows Error Reporting, "no disk", file open errors).
	const UINT error_mode = SetErrorMode(0);
	SetErrorMode(error_mode | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

	// A report left by an earlier run would look like a failure of this one: keep it as .bkp, like the log.
	if (const DWORD error = unattended_mode::rotate_old_report())
		Msg("! [unattended] Could not move the old crash report aside (error %lu): this run's report gets its own name.", error);

	Msg("* [unattended] Failure dialogs are off. A failure writes '%s' and exits with a non-zero code.",
		unattended_mode::report_path);
}

void xrDebug::unattended_exit(const char* kind, const char* message, int exit_code)
{
	if (!unattended_mode::begin_failure(kind, exit_code))
		unattended_mode::finish_nested(kind);

	unattended_mode::begin_capture();
	if (shared_str_initialized)
	{
		Msg("! %s", message ? message : "");
		Msg("stack trace:\n");
		auto s = xr_StackWalker();
		s.ShowCallstack();
	}

	unattended_mode::finish(kind, message, exit_code, nullptr);
	ExitProcess((UINT)exit_code);
}

void xrDebug::gather_info(const char* expression, const char* description, const char* argument0, const char* argument1,
                          const char* file, int line, const char* function, LPSTR assertion_info,
                          u32 const assertion_info_size)
{
	if (!expression)
		expression = "<no expression>";
	LPSTR buffer_base = assertion_info;
	LPSTR buffer = assertion_info;
	int assertion_size = (int)assertion_info_size;
	LPCSTR endline = "\n";
	LPCSTR prefix = "[error]";
	bool extended_description = (description && !argument0 && strchr(description, '\n'));
	for (int i = 0; i < 2; ++i)
	{
		if (!i)
			buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sFATAL ERROR%s%s", endline,
			                     endline, endline);
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sExpression    : %s%s", prefix,
		                     expression, endline);
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sFunction      : %s%s", prefix,
		                     function, endline);
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sFile          : %s%s", prefix, file,
		                     endline);
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sLine          : %d%s", prefix, line,
		                     endline);

		if (extended_description)
		{
			buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s%s", endline, description,
			                     endline);
			if (argument0)
			{
				if (argument1)
				{
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s", argument0,
					                     endline);
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s", argument1,
					                     endline);
				}
				else
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s", argument0,
					                     endline);
			}
		}
		else
		{
			buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sDescription   : %s%s", prefix,
			                     description, endline);
			if (argument0)
			{
				if (argument1)
				{
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sArgument 0    : %s%s",
					                     prefix, argument0, endline);
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sArgument 1    : %s%s",
					                     prefix, argument1, endline);
				}
				else
					buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%sArguments     : %s%s",
					                     prefix, argument0, endline);
			}
		}

		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s", endline);
		if (!i)
		{
			if (shared_str_initialized)
			{
				Msg("%s", assertion_info);
				xrLogger::FlushLog();
			}
			buffer = assertion_info;
			endline = "\r\n";
			prefix = "";
		}
	}

#ifdef USE_MEMORY_MONITOR
    memory_monitor::flush_each_time(true);
    memory_monitor::flush_each_time(false);
#endif //-USE_MEMORY_MONITOR

	if (!IsDebuggerPresent() && !strstr(GetCommandLine(), "-no_call_stack_assert"))
	{
		if (shared_str_initialized)
			Msg("stack trace:\n");

        LogStackTrace(nullptr, true);

#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
		buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "stack trace:%s%s", endline, endline);
#endif //-USE_OWN_ERROR_MESSAGE_WINDOW

		//        BuildStackTrace();

		//        for (int i = 2; i < g_stackTraceCount; ++i)
		//        {
		//            if (shared_str_initialized)
		//                Msg("%s", g_stackTrace[i]);
		//
		//#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
		//            buffer += xr_sprintf(buffer, assertion_size - u32(buffer - buffer_base), "%s%s", g_stackTrace[i], endline);
		//#endif //-USE_OWN_ERROR_MESSAGE_WINDOW
		//        }

		if (shared_str_initialized)
			xrLogger::FlushLog();

		// Unattended runs leave the user's clipboard alone.
		if (!unattended())
			os_clipboard::copy_to_clipboard(assertion_info);
	}
}

void xrDebug::do_exit(const std::string& message)
{
	if (unattended())
		unattended_exit("check_or_exit", message.c_str(), UNATTENDED_EXIT_CHECK_OR_EXIT);

	xrLogger::FlushLog();
	MessageBox(NULL, message.c_str(), "Error", MB_OK | MB_ICONERROR | MB_SYSTEMMODAL);
	TerminateProcess(GetCurrentProcess(), 1);
}

#ifdef NO_BUG_TRAP
//AVO: simplified function
void xrDebug::backend(const char* expression, const char* description, const char* argument0, const char* argument1,
                      const char* file, int line, const char* function, bool& ignore_always)
{
	const bool unattended_run = unattended();
	if (unattended_run && !unattended_mode::begin_failure("fatal_error", UNATTENDED_EXIT_FATAL_ERROR))
		unattended_mode::finish_nested("A fatal error");

	// we save first
	// (unattended runs save only after the error and the call stack are on disk, see below)
	if (!unattended_run)
		crash_saving::save();
    
	static xrCriticalSection CS
#ifdef PROFILE_CRITICAL_SECTIONS
        (MUTEX_PROFILE_ID(xrDebug::backend))
#endif //-PROFILE_CRITICAL_SECTIONS
		;

	CS.Enter();

	string4096 assertion_info;

	if (unattended_run)
		unattended_mode::begin_capture();

	gather_info(expression, description, argument0, argument1, file, line, function, assertion_info,
	            sizeof(assertion_info));

	if (unattended_run)
	{
		unattended_mode::end_capture();
		crash_saving::save();
	}

	LPCSTR endline = "\r\n";
	LPSTR buffer = assertion_info + xr_strlen(assertion_info);
	if (!unattended_run)
		buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]),
		                     "%sPress OK to abort execution%s", endline, endline);

	if (handler)
		handler();

	xrLogger::FlushLog();

    if (IsDebuggerPresent())
        DebugBreak();

	if (unattended_run)
		unattended_mode::finish("fatal_error", assertion_info, UNATTENDED_EXIT_FATAL_ERROR, nullptr);

	ShowCursor(true);
	ShowWindow(GetActiveWindow(), SW_FORCEMINIMIZE);
	MessageBox(
		NULL,
		assertion_info,
		"Fatal Error",
		MB_OK | MB_ICONERROR | MB_SYSTEMMODAL
	);

	CS.Leave();

	TerminateProcess(GetCurrentProcess(), 1);
}

//-AVO
#else
void xrDebug::backend(const char* expression, const char* description, const char* argument0, const char* argument1, const char* file, int line, const char* function, bool& ignore_always)
{
    static xrCriticalSection CS
#ifdef PROFILE_CRITICAL_SECTIONS
        (MUTEX_PROFILE_ID(xrDebug::backend))
#endif // PROFILE_CRITICAL_SECTIONS
        ;

    CS.Enter();

    error_after_dialog = true;

    string4096 assertion_info;

    gather_info(expression, description, argument0, argument1, file, line, function, assertion_info, sizeof(assertion_info));

#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
    LPCSTR endline = "\r\n";
    LPSTR buffer = assertion_info + xr_strlen(assertion_info);
    buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]), "%sPress CANCEL to abort execution%s", endline, endline);

    buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]), "Press TRY AGAIN to continue execution%s", endline);
    buffer += xr_sprintf(buffer, sizeof(assertion_info) - u32(buffer - &assertion_info[0]), "Press CONTINUE to continue execution and ignore all the errors of this type%s%s", endline, endline);
#endif // USE_OWN_ERROR_MESSAGE_WINDOW

    if (handler)
        handler();

    if (get_on_dialog())
        get_on_dialog() (true);

    FlushLog();

#ifdef XRCORE_STATIC
    MessageBox (NULL,assertion_info,"X-Ray error",MB_OK|MB_ICONERROR|MB_SYSTEMMODAL);
#else
# ifdef USE_OWN_ERROR_MESSAGE_WINDOW
    ShowCursor(true);
    ShowWindow(GetActiveWindow(), SW_FORCEMINIMIZE);
    int result =
        MessageBox(
        GetTopWindow(NULL),
        assertion_info,
        "Fatal Error",
        /*MB_CANCELTRYCONTINUE*/MB_OK | MB_ICONERROR | /*MB_SYSTEMMODAL |*/ MB_DEFBUTTON1 | MB_SETFOREGROUND
        );

    switch (result)
    {
    case IDCANCEL:
    {
# ifdef USE_BUG_TRAP
        BT_SetUserMessage(assertion_info);
# endif // USE_BUG_TRAP
        DEBUG_INVOKE;
        break;
    }
    case IDTRYAGAIN:
    {
        error_after_dialog = false;
        break;
    }
    case IDCONTINUE:
    {
        error_after_dialog = false;
        ignore_always = true;
        break;
    }
    case IDOK:
    {
        FlushLog();
        TerminateProcess(GetCurrentProcess(), 1);
    }
    default:
        DEBUG_INVOKE;
    }
# else // USE_OWN_ERROR_MESSAGE_WINDOW
# ifdef USE_BUG_TRAP
    BT_SetUserMessage (assertion_info);
# endif // USE_BUG_TRAP
    DEBUG_INVOKE;
# endif // USE_OWN_ERROR_MESSAGE_WINDOW
#endif

    if (get_on_dialog())
        get_on_dialog() (false);

    CS.Leave();
}
#endif

LPCSTR xrDebug::error2string(long code)
{
	char* result = 0;
	static string1024 desc_storage;

#ifdef _M_AMD64
#else
	WCHAR err_result[1024];
    DXGetErrorDescription(code,err_result,sizeof(err_result));
	wcstombs(result, err_result, sizeof(err_result));
#endif
	if (0 == result)
	{
		FormatMessage(FORMAT_MESSAGE_FROM_SYSTEM, 0, code, 0, desc_storage, sizeof(desc_storage) - 1, 0);
		result = desc_storage;
	}
	return result;
}

void xrDebug::error(long hr, const char* expr, const char* file, int line, const char* function, bool& ignore_always)
{
	backend(expr, error2string(hr), 0, 0, file, line, function, ignore_always);
}

void xrDebug::error(long hr, const char* expr, const char* e2, const char* file, int line, const char* function,
                    bool& ignore_always)
{
	backend(expr, error2string(hr), e2, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const char* file, int line, const char* function, bool& ignore_always)
{
	backend(e1, "assertion failed", 0, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const std::string& e2, const char* file, int line, const char* function,
                   bool& ignore_always)
{
	backend(e1, e2.c_str(), 0, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const char* e2, const char* file, int line, const char* function,
                   bool& ignore_always)
{
	backend(e1, e2, 0, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const char* e2, const char* e3, const char* file, int line, const char* function,
                   bool& ignore_always)
{
	backend(e1, e2, e3, 0, file, line, function, ignore_always);
}

void xrDebug::fail(const char* e1, const char* e2, const char* e3, const char* e4, const char* file, int line,
                   const char* function, bool& ignore_always)
{
	backend(e1, e2, e3, e4, file, line, function, ignore_always);
}

bool ignore_verify = true;

//AVO: print, dont crash
void xrDebug::soft_fail(LPCSTR e1, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s", file, line, function, e1);
}

void xrDebug::soft_fail(LPCSTR e1, const std::string& e2, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s", file, line, function, e1, e2.c_str());
}

void xrDebug::soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s", file, line, function, e1, e2);
}

void xrDebug::soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s %s", file, line, function, e1, e2, e3);
}

void xrDebug::soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s %s %s", file, line, function, e1, e2, e3, e4);
}

void xrDebug::soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR e5, LPCSTR file, int line, LPCSTR function)
{
	if (!ignore_verify)
	Msg("! VERIFY_FAILED: %s[%d] {%s}  %s %s %s %s %s", file, line, function, e1, e2, e3, e4, e5);
}

//-AVO

void __cdecl xrDebug::fatal(const char* file, int line, const char* function, const char* F, ...)
{
	string1024 buffer;

	va_list p;
	va_start(p, F);
	vsprintf(buffer, F, p);
	va_end(p);

	bool ignore_always = true;

	backend(nullptr, "fatal error", buffer, 0, file, line, function, ignore_always);
}

typedef void (*full_memory_stats_callback_type)(bool);
XRCORE_API full_memory_stats_callback_type g_full_memory_stats_callback = 0;

int out_of_memory_handler(size_t size)
{
	Msg("* [x-ray]: OOM requesting %lld bytes", size);

	if (g_full_memory_stats_callback)
		g_full_memory_stats_callback(true);
	else
	{
		Memory.mem_compact();
		size_t process_heap = Memory.mem_usage();
        u32 eco_strings_count = 0;
        u32 eco_strings_unique_count = 0;
		int eco_strings = (int)g_pStringContainer->stat_economy(eco_strings_count, eco_strings_unique_count);
		size_t smem_usage = 0;
		s64 eco_smem = g_pSharedMemoryContainer->stat_economy(&smem_usage);
		Msg("* [x-ray]: process heap[%llu K]", process_heap / 1024);
		Msg("* [x-ray]: strings: memory[%ld K], count[%lu], unique[%lu]", eco_strings / 1024, eco_strings_count, eco_strings_unique_count);
		Msg("* [x-ray]: shared memory: memory[%zu K], economy[%lld K]", smem_usage / 1024, eco_smem / 1024);
	}

	Debug.fatal(DEBUG_INFO, "Out of memory. Memory request: %lld K", size / 1024);
	return 1;
}

extern LPCSTR log_name();

XRCORE_API string_path g_bug_report_file;

void CALLBACK PreErrorHandler(INT_PTR)
{
#ifdef USE_BUG_TRAP
    if (!xr_FS || !FS.m_Flags.test(CLocatorAPI::flReady))
        return;

    string_path log_folder;

    __try
    {
        FS.update_path(log_folder, "$logs$", "");
        if ((log_folder[0] != '\\') && (log_folder[1] != ':'))
        {
            string256 current_folder;
            _getcwd(current_folder, sizeof(current_folder));

            string256 relative_path;
            xr_strcpy(relative_path, sizeof(relative_path), log_folder);
            strconcat(sizeof(log_folder), log_folder, current_folder, "\\", relative_path);
        }
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        xr_strcpy(log_folder, sizeof(log_folder), "logs");
    }

    string_path temp;
    strconcat(sizeof(temp), temp, log_folder, log_name());
    BT_AddLogFile(temp);

    if (*g_bug_report_file)
        BT_AddLogFile(g_bug_report_file);

    BT_SaveSnapshot(0);
#endif // USE_BUG_TRAP
}

#ifdef USE_BUG_TRAP
void SetupExceptionHandler(const bool& dedicated)
{
	UINT prevMode = SetErrorMode(SEM_NOGPFAULTERRORBOX);
	SetErrorMode(prevMode|SEM_NOGPFAULTERRORBOX);
    BT_InstallSehFilter();
#if 1//ndef USE_OWN_ERROR_MESSAGE_WINDOW
    if (!dedicated && !strstr(GetCommandLine(), "-silent_error_mode"))
        BT_SetActivityType(BTA_SHOWUI);
    else
        BT_SetActivityType(BTA_SAVEREPORT);
#else // USE_OWN_ERROR_MESSAGE_WINDOW
    BT_SetActivityType (BTA_SAVEREPORT);
#endif // USE_OWN_ERROR_MESSAGE_WINDOW

    BT_SetDialogMessage(
        BTDM_INTRO2,
        "\
                                                This is X-Ray Engine v1.6 crash reporting client. \
                                                                                                                                                                        To help the development process, \
                                                                                                                                                                                                                                                                                                                                                                                                                                                                please Submit Bug or save report and email it manually (button More...).\
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                \r\nMany thanks in advance and sorry for the inconvenience."
                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                );

    BT_SetPreErrHandler(PreErrorHandler, 0);
    BT_SetAppName("XRay Engine");
    BT_SetReportFormat(BTRF_TEXT);
    BT_SetFlags(/**/BTF_DETAILEDMODE | /**BTF_EDIETMAIL | /**/BTF_ATTACHREPORT /**| BTF_LISTPROCESSES /**| BTF_SHOWADVANCEDUI /**| BTF_SCREENCAPTURE/**/);

    u32 const minidump_flags =
#ifndef MASTER_GOLD
        (
        MiniDumpWithDataSegs |
        // MiniDumpWithFullMemory |
// MiniDumpWithHandleData |
// MiniDumpFilterMemory |
// MiniDumpScanMemory |
// MiniDumpWithUnloadedModules |
# ifndef _EDITOR
        MiniDumpWithIndirectlyReferencedMemory |
# endif // _EDITOR
// MiniDumpFilterModulePaths |
// MiniDumpWithProcessThreadData |
// MiniDumpWithPrivateReadWriteMemory |
// MiniDumpWithoutOptionalData |
// MiniDumpWithFullMemoryInfo |
// MiniDumpWithThreadInfo |
        // MiniDumpWithCodeSegs |
        0
        );
#else // #ifndef MASTER_GOLD
        dedicated ?
    MiniDumpNoDump :
                   (
                   MiniDumpWithDataSegs |
                   // MiniDumpWithFullMemory |
// MiniDumpWithHandleData |
// MiniDumpFilterMemory |
// MiniDumpScanMemory |
// MiniDumpWithUnloadedModules |
# ifndef _EDITOR
                   MiniDumpWithIndirectlyReferencedMemory |
# endif // _EDITOR
// MiniDumpFilterModulePaths |
// MiniDumpWithProcessThreadData |
// MiniDumpWithPrivateReadWriteMemory |
// MiniDumpWithoutOptionalData |
// MiniDumpWithFullMemoryInfo |
// MiniDumpWithThreadInfo |
                   // MiniDumpWithCodeSegs |
                   0
                   );
#endif // #ifndef MASTER_GOLD

    BT_SetDumpType(minidump_flags);
    BT_SetSupportEMail("cop-crash-report@stalker-game.com");
    // BT_SetSupportServer ("localhost", 9999);
    // BT_SetSupportURL ("www.gsc-game.com");
}
#endif //-USE_BUG_TRAP

//extern void BuildStackTrace(struct _EXCEPTION_POINTERS* pExceptionInfo);
typedef LONG WINAPI UnhandledExceptionFilterType(struct _EXCEPTION_POINTERS* pExceptionInfo);
typedef LONG (__stdcall* PFNCHFILTFN)(EXCEPTION_POINTERS* pExPtrs);
extern "C" BOOL __stdcall SetCrashHandlerFilter(PFNCHFILTFN pFn);

static UnhandledExceptionFilterType* previous_filter = 0;

#ifdef USE_OWN_MINI_DUMP
typedef BOOL (WINAPI* MINIDUMPWRITEDUMP)(HANDLE hProcess, DWORD dwPid, HANDLE hFile, MINIDUMP_TYPE DumpType,
    CONST PMINIDUMP_EXCEPTION_INFORMATION ExceptionParam,
    CONST PMINIDUMP_USER_STREAM_INFORMATION UserStreamParam,
    CONST PMINIDUMP_CALLBACK_INFORMATION CallbackParam
    );

void save_mini_dump (_EXCEPTION_POINTERS* pExceptionInfo, LPSTR saved_path = nullptr, u32 saved_path_size = 0)
{
    // firstly see if dbghelp.dll is around and has the function we need
// look next to the EXE first, as the one in System32 might be old
    // (e.g. Windows 2000)
    HMODULE hDll = NULL;
    string_path szDbgHelpPath;

    if (GetModuleFileName( NULL, szDbgHelpPath, _MAX_PATH ))
    {
        char* pSlash = strchr( szDbgHelpPath, '\\' );
        if (pSlash)
        {
            xr_strcpy (pSlash+1, sizeof(szDbgHelpPath)-(pSlash - szDbgHelpPath), "DBGHELP.DLL" );
            hDll = ::LoadLibrary( szDbgHelpPath );
        }
    }

    if (hDll==NULL)
    {
        // load any version we can
        hDll = ::LoadLibrary( "DBGHELP.DLL" );
    }

    LPCTSTR szResult = NULL;

    if (hDll)
    {
        MINIDUMPWRITEDUMP pDump = (MINIDUMPWRITEDUMP)::GetProcAddress( hDll, "MiniDumpWriteDump" );
        if (pDump)
        {
            string_path szDumpPath;
            string_path szScratch;
            string64 t_stemp;

            timestamp (t_stemp);
            xr_strcpy ( szDumpPath, Core.ApplicationName);
            xr_strcat ( szDumpPath, "_" );
            xr_strcat ( szDumpPath, Core.UserName );
            xr_strcat ( szDumpPath, "_" );
            xr_strcat ( szDumpPath, t_stemp );
            xr_strcat ( szDumpPath, ".mdmp" );

            __try
            {
                if (FS.path_exist("$logs$"))
                    FS.update_path (szDumpPath,"$logs$",szDumpPath);
            }
            __except( EXCEPTION_EXECUTE_HANDLER )
            {
                string_path temp;
                xr_strcpy (temp,szDumpPath);
                xr_strcpy (szDumpPath,"logs/");
                xr_strcat (szDumpPath,temp);
            }

            // create the file
            HANDLE hFile = ::CreateFile( szDumpPath, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
            if (INVALID_HANDLE_VALUE==hFile)
            {
                // try to place into current directory
                MoveMemory (szDumpPath,szDumpPath+5,strlen(szDumpPath));
                hFile = ::CreateFile( szDumpPath, GENERIC_WRITE, FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
            }
            if (hFile!=INVALID_HANDLE_VALUE)
            {
                _MINIDUMP_EXCEPTION_INFORMATION ExInfo;

                ExInfo.ThreadId = ::GetCurrentThreadId();
                ExInfo.ExceptionPointers = pExceptionInfo;
                ExInfo.ClientPointers = NULL;

                // write the dump
                MINIDUMP_TYPE dump_flags = MINIDUMP_TYPE(MiniDumpNormal | MiniDumpFilterMemory | MiniDumpScanMemory );

                BOOL bOK = pDump( GetCurrentProcess(), GetCurrentProcessId(), hFile, dump_flags, &ExInfo, NULL, NULL );
                if (bOK)
                {
                    xr_sprintf( szScratch, "Saved dump file to '%s'", szDumpPath );
                    szResult = szScratch;
                    if (saved_path)
                        xr_strcpy(saved_path, saved_path_size, szDumpPath);
                    // retval = EXCEPTION_EXECUTE_HANDLER;
                }
                else
                {
                    xr_sprintf( szScratch, "Failed to save dump file to '%s' (error %d)", szDumpPath, GetLastError() );
                    szResult = szScratch;
                }
                ::CloseHandle(hFile);
            }
            else
            {
                xr_sprintf( szScratch, "Failed to create dump file '%s' (error %d)", szDumpPath, GetLastError() );
                szResult = szScratch;
            }

            if (shared_str_initialized)
                Msg("* %s", szResult);
        }
        else
        {
            szResult = "DBGHELP.DLL too old";
        }
    }
    else
    {
        szResult = "DBGHELP.DLL not found";
    }
}
#endif //-USE_OWN_MINI_DUMP

void format_message(LPSTR buffer, const u32& buffer_size)
{
	LPVOID message;
	DWORD error_code = GetLastError();

	if (!error_code)
	{
		*buffer = 0;
		return;
	}

	FormatMessage(
		FORMAT_MESSAGE_ALLOCATE_BUFFER |
		FORMAT_MESSAGE_FROM_SYSTEM,
		NULL,
		error_code,
		MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
		(LPSTR)&message,
		0,
		NULL
	);

	xr_sprintf(buffer, buffer_size, "[error][%8d] : %s", error_code, message);
	LocalFree(message);
}

#ifndef _EDITOR
#include <errorrep.h>
#pragma comment( lib, "faultrep.lib" )
#endif //-!_EDITOR

#ifdef NO_BUG_TRAP
//AVO: simplify function
LONG WINAPI UnhandledFilter(_EXCEPTION_POINTERS* pExceptionInfo)
{
	const bool unattended_run = xrDebug::unattended();
	const EXCEPTION_RECORD* exception_record = pExceptionInfo ? pExceptionInfo->ExceptionRecord : nullptr;
	const DWORD exception_code = exception_record ? exception_record->ExceptionCode : 0;
	const void* exception_address = exception_record ? exception_record->ExceptionAddress : nullptr;
	if (unattended_run && !unattended_mode::begin_failure("unhandled_exception", (int)exception_code))
		unattended_mode::finish_nested(unattended_mode::describe_exception(exception_code, exception_address));

    xrLogger::SetImmediateMode(true);
	string256 error_message;
	format_message(error_message, sizeof(error_message));

	CONTEXT save = *pExceptionInfo->ContextRecord;
	//    BuildStackTrace(pExceptionInfo);
	*pExceptionInfo->ContextRecord = save;

    if (Debug.get_crashhandler())
        Debug.get_crashhandler()();

	if (unattended_run)
	{
		unattended_mode::begin_capture();
		if (shared_str_initialized)
			Msg("! %s", unattended_mode::describe_exception(exception_code, exception_address));
	}

	if (shared_str_initialized)
		Msg("stack trace:\n");

    LogStackTrace(nullptr, true);

	if (!IsDebuggerPresent() && !unattended_run)
	{
		os_clipboard::copy_to_clipboard("stack trace:\r\n\r\n");
	}

	//    string4096 buffer;
	//    for (int i = 0; i < g_stackTraceCount; ++i)
	//    {
	//        if (shared_str_initialized)
	//            Msg("%s", g_stackTrace[i]);
	//        xr_sprintf(buffer, sizeof(buffer), "%s\r\n", g_stackTrace[i]);
	//#ifdef DEBUG
	//        if (!IsDebuggerPresent())
	//            os_clipboard::update_clipboard(buffer);
	//#endif //-DEBUG
	//    }

	if (*error_message)
	{
		if (shared_str_initialized)
			Msg("\n%s", error_message);

		xr_strcat(error_message, sizeof(error_message), "\r\n");
#ifdef DEBUG
        if (!IsDebuggerPresent())
            os_clipboard::update_clipboard(buffer);
#endif //-DEBUG
	}

	if (pExceptionInfo->ExceptionRecord)
	{
		Msg("at address 0x%p", pExceptionInfo->ExceptionRecord->ExceptionAddress);
	}
	//return EXCEPTION_CONTINUE_EXECUTION;

	if (unattended_run)
		unattended_mode::end_capture();

    xrLogger::FlushLog();

	static string_path dump_path;
	dump_path[0] = 0;
# ifdef USE_OWN_MINI_DUMP
	save_mini_dump(pExceptionInfo, dump_path, (u32)sizeof(dump_path));
# endif // USE_OWN_MINI_DUMP

    if (IsDebuggerPresent())
        DebugBreak();

	// Unattended: exit with the exception code itself (what Windows reports for a crash) instead of
	// returning to the system, which could show a "stopped working" dialog.
	if (unattended_run)
		unattended_mode::finish("unhandled_exception", unattended_mode::describe_exception(exception_code, exception_address),
								(int)exception_code, dump_path);

	ShowCursor(true);
	ShowWindow(GetActiveWindow(), SW_FORCEMINIMIZE);
	MessageBox(
		GetTopWindow(NULL),
		"Unhandled exception occured. See log for details",
		"Fatal Error",
		MB_OK | MB_ICONERROR | MB_SYSTEMMODAL
	);
	//    TerminateProcess(GetCurrentProcess(), 1);

	return (EXCEPTION_CONTINUE_SEARCH);
}

//-AVO
#else
LONG WINAPI UnhandledFilter(_EXCEPTION_POINTERS* pExceptionInfo)
{
    string256 error_message;
    format_message(error_message, sizeof(error_message));

    if (!error_after_dialog && !strstr(GetCommandLine(), "-no_call_stack_assert"))
    {
        CONTEXT save = *pExceptionInfo->ContextRecord;
        BuildStackTrace(pExceptionInfo);
        *pExceptionInfo->ContextRecord = save;

        if (shared_str_initialized)
            Msg("stack trace:\n");

        if (!IsDebuggerPresent())
        {
            os_clipboard::copy_to_clipboard("stack trace:\r\n\r\n");
        }

        string4096 buffer;
        for (int i = 0; i < g_stackTraceCount; ++i)
        {
            if (shared_str_initialized)
                Msg("%s", g_stackTrace[i]);
            xr_sprintf(buffer, sizeof(buffer), "%s\r\n", g_stackTrace[i]);
#ifdef DEBUG
            if (!IsDebuggerPresent())
                os_clipboard::update_clipboard(buffer);
#endif //-DEBUG
        }

        if (*error_message)
        {
            if (shared_str_initialized)
                Msg("\n%s", error_message);

            xr_strcat(error_message, sizeof(error_message), "\r\n");
#ifdef DEBUG
            if (!IsDebuggerPresent())
                os_clipboard::update_clipboard(buffer);
#endif //-DEBUG
        }
    }

    if (shared_str_initialized)
        FlushLog();

#ifndef USE_OWN_ERROR_MESSAGE_WINDOW
# ifdef USE_OWN_MINI_DUMP
    save_mini_dump (pExceptionInfo);
# endif // USE_OWN_MINI_DUMP
#else // USE_OWN_ERROR_MESSAGE_WINDOW
    if (!error_after_dialog)
    {
        if (Debug.get_on_dialog())
            Debug.get_on_dialog() (true);
        MessageBox(
            NULL,
            "Fatal error occured\n\nPress OK to abort program execution",
            "Fatal Error",
            MB_OK | MB_ICONERROR | MB_SYSTEMMODAL
            );
    }

#endif // USE_OWN_ERROR_MESSAGE_WINDOW

#ifndef _EDITOR
    ReportFault(pExceptionInfo, 0);
#endif

    if (!previous_filter)
    {
#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
        if (Debug.get_on_dialog())
            Debug.get_on_dialog() (false);
#endif // USE_OWN_ERROR_MESSAGE_WINDOW

        return (EXCEPTION_CONTINUE_SEARCH);
    }

    previous_filter(pExceptionInfo);

#ifdef USE_OWN_ERROR_MESSAGE_WINDOW
    if (Debug.get_on_dialog())
        Debug.get_on_dialog() (false);
#endif // USE_OWN_ERROR_MESSAGE_WINDOW
    return (EXCEPTION_CONTINUE_SEARCH);
}
#endif //-NO_BUG_TRAP

//////////////////////////////////////////////////////////////////////
#ifdef M_BORLAND
namespace std
{
    extern new_handler _RTLENTRY _EXPFUNC set_new_handler(new_handler new_p);
};

static void __cdecl def_new_handler()
{
    FATAL ("Out of memory.");
}

void xrDebug::_initialize (const bool& dedicated)
{
    handler = 0;
    m_on_dialog = 0;
    std::set_new_handler (def_new_handler); // exception-handler for 'out of memory' condition
    // ::SetUnhandledExceptionFilter (UnhandledFilter); // exception handler to all "unhandled" exceptions
}
#else
typedef int (__cdecl* _PNH)(size_t);
_CRTIMP int __cdecl _set_new_mode(int);
//_CRTIMP _PNH __cdecl _set_new_handler(_PNH);

#ifdef LEGACY_CODE
#ifndef USE_BUG_TRAP
void _terminate()
{
    if (strstr(GetCommandLine(),"-silent_error_mode"))
        exit (-1);

    string4096 assertion_info;

    Debug.gather_info (
        nullptr,
        "Unexpected application termination",
        0,
        0,
#ifdef ANONYMOUS_BUILD
        "",
        0,
#else
        __FILE__,
        __LINE__,
#endif
#ifndef _EDITOR
        __FUNCTION__,
#else // _EDITOR
        "",
#endif // _EDITOR
        assertion_info
        );

    LPCSTR endline = "\r\n";
    LPSTR buffer = assertion_info + xr_strlen(assertion_info);
    buffer += xr_sprintf(buffer, sizeof(buffer), "Press OK to abort execution%s",endline);

    MessageBox (
        GetTopWindow(NULL),
        assertion_info,
        "Fatal Error",
        MB_OK|MB_ICONERROR|MB_SYSTEMMODAL
        );

    exit (-1);
    // FATAL ("Unexpected application termination");
}
#endif //-!USE_BUG_TRAP
#endif //-LEGACY_CODE

static void handler_base(LPCSTR reason_string)
{
	bool ignore_always = false;
	Debug.backend(
		nullptr,
		reason_string,
		0,
		0,
		DEBUG_INFO,
		ignore_always
	);
}

static void invalid_parameter_handler(
	const wchar_t* expression,
	const wchar_t* function,
	const wchar_t* file,
	unsigned int line,
	uintptr_t reserved
)
{
	bool ignore_always = false;

	string4096 expression_;
	string4096 function_;
	string4096 file_;
	size_t converted_chars = 0;
	// errno_t err =
	if (expression)
		wcstombs_s(
			&converted_chars,
			expression_,
			sizeof(expression_),
			expression,
			(wcslen(expression) + 1) * 2 * sizeof(char)
		);
	else
		xr_strcpy(expression_, "");

	if (function)
		wcstombs_s(
			&converted_chars,
			function_,
			sizeof(function_),
			function,
			(wcslen(function) + 1) * 2 * sizeof(char)
		);
	else
		xr_strcpy(function_, __FUNCTION__);

	if (file)
		wcstombs_s(
			&converted_chars,
			file_,
			sizeof(file_),
			file,
			(wcslen(file) + 1) * 2 * sizeof(char)
		);
	else
	{
		line = __LINE__;
		xr_strcpy(file_, __FILE__);
	}

	Debug.backend(
		expression_,
		"invalid parameter",
		0,
		0,
		file_,
		line,
		function_,
		ignore_always
	);
}

static void pure_call_handler()
{
	handler_base("pure virtual function call");
}

#ifdef XRAY_USE_EXCEPTIONS
static void unexpected_handler()
{
    handler_base("unexpected program termination");
}
#endif // XRAY_USE_EXCEPTIONS

static void abort_handler(int signal)
{
	handler_base("application is aborting");
}

static void floating_point_handler(int signal)
{
	handler_base("floating point error");
}

static void illegal_instruction_handler(int signal)
{
	handler_base("illegal instruction");
}

// static void storage_access_handler (int signal)
// {
// handler_base ("illegal storage access");
// }

static void termination_handler(int signal)
{
	handler_base("termination with exit code 3");
}

void debug_on_thread_spawn()
{
#ifdef USE_BUG_TRAP
    BT_SetTerminate();
#else // USE_BUG_TRAP
	//std::set_terminate (_terminate);
#endif // USE_BUG_TRAP

	_set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
	signal(SIGABRT, abort_handler);
	signal(SIGABRT_COMPAT, abort_handler);
	signal(SIGFPE, floating_point_handler);
	signal(SIGILL, illegal_instruction_handler);
	signal(SIGINT, 0);
	// signal (SIGSEGV, storage_access_handler);
	signal(SIGTERM, termination_handler);

	_set_invalid_parameter_handler(&invalid_parameter_handler);

	_set_new_mode(1);
	_set_new_handler(&out_of_memory_handler);
	// std::set_new_handler (&std_out_of_memory_handler);

	_set_purecall_handler(&pure_call_handler);

#if 0// should be if we use exceptions
    std::set_unexpected(_terminate);
#endif
}

void xrDebug::_initialize(const bool& dedicated)
{
	static bool is_dedicated = dedicated;

	*g_bug_report_file = 0;

	debug_on_thread_spawn();

#ifdef USE_BUG_TRAP
    SetupExceptionHandler(is_dedicated);
#endif // USE_BUG_TRAP
	previous_filter = ::SetUnhandledExceptionFilter(UnhandledFilter); // exception handler to all "unhandled" exceptions

#if 0
    struct foo
    {
        static void recurs(const u32& count)
        {
            if (!count)
                return;

            _alloca (4096);
            recurs (count - 1);
        }
    };
    foo::recurs (u32(-1));
    std::terminate ();
#endif // 0
}
#endif
