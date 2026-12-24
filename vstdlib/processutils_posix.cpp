//========= Copyright Valve Corporation, All rights reserved. ============//
//
// POSIX implementation of IProcessUtils. The original implementation was
// Windows-only, which left Puzzle Maker unable to launch its map tools on
// POSIX targets.
//
//===========================================================================//

#include "vstdlib/iprocessutils.h"
#include "tier1/interface.h"
#include "tier1/tier1.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <string>
#include <string.h>
#include <vector>
#include <sys/ioctl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

class CPosixProcessUtils : public CTier1AppSystem<IProcessUtils>
{
	typedef CTier1AppSystem<IProcessUtils> BaseClass;

public:
	CPosixProcessUtils() : BaseClass(false), m_hCurrentProcess(PROCESS_HANDLE_INVALID),
		m_bInitialized(false), m_bRunning(false), m_nExitCode(-1),
		m_nStdin(-1), m_nStdout(-1)
	{
	}

	virtual InitReturnVal_t Init()
	{
		InitReturnVal_t result = BaseClass::Init();
		if (result != INIT_OK)
			return result;
		m_bInitialized = true;
		return INIT_OK;
	}

	virtual void Shutdown()
	{
		if (m_bRunning)
			AbortProcess(m_hCurrentProcess);
		ClosePipes();
		m_bInitialized = false;
		BaseClass::Shutdown();
	}

	virtual ProcessHandle_t StartProcess(const char *pCommandLine, bool bConnectStdPipes)
	{
		std::vector<std::string> args;
		if (!Tokenize(pCommandLine, args) || args.empty())
			return PROCESS_HANDLE_INVALID;
		return StartArguments(args, bConnectStdPipes);
	}

	virtual ProcessHandle_t StartProcess(int argc, const char **argv, bool bConnectStdPipes)
	{
		if (argc <= 0 || !argv)
			return PROCESS_HANDLE_INVALID;
		std::vector<std::string> args;
		for (int i = 0; i < argc; ++i)
		{
			if (!argv[i])
				return PROCESS_HANDLE_INVALID;
			args.push_back(argv[i]);
		}
		return StartArguments(args, bConnectStdPipes);
	}

	virtual void CloseProcess(ProcessHandle_t hProcess)
	{
		if (hProcess == PROCESS_HANDLE_INVALID || hProcess != m_hCurrentProcess)
			return;
		WaitUntilProcessCompletes(hProcess);
		ClosePipes();
		m_hCurrentProcess = PROCESS_HANDLE_INVALID;
	}

	virtual void AbortProcess(ProcessHandle_t hProcess)
	{
		if (hProcess == PROCESS_HANDLE_INVALID || hProcess != m_hCurrentProcess)
			return;
		if (m_bRunning)
		{
			kill((pid_t)hProcess, SIGTERM);
			for (int i = 0; i < 20 && m_bRunning; ++i)
			{
				PollExit();
				if (m_bRunning)
					usleep(10000);
			}
			if (m_bRunning)
			{
				kill((pid_t)hProcess, SIGKILL);
				while (waitpid((pid_t)hProcess, &m_nWaitStatus, 0) < 0 && errno == EINTR) {}
				m_bRunning = false;
				m_nExitCode = 128 + SIGKILL;
			}
		}
		ClosePipes();
		m_hCurrentProcess = PROCESS_HANDLE_INVALID;
	}

	virtual bool IsProcessComplete(ProcessHandle_t hProcess)
	{
		if (hProcess == PROCESS_HANDLE_INVALID || hProcess != m_hCurrentProcess)
			return true;
		PollExit();
		return !m_bRunning;
	}

	virtual void WaitUntilProcessCompletes(ProcessHandle_t hProcess)
	{
		if (hProcess == PROCESS_HANDLE_INVALID || hProcess != m_hCurrentProcess)
			return;
		while (m_bRunning)
		{
			PumpOutput();
			PollExit();
			if (m_bRunning)
				usleep(10000);
		}
		PumpOutput();
	}

	virtual int SendProcessInput(ProcessHandle_t hProcess, char *pBuf, int nBufLen)
	{
		if (hProcess != m_hCurrentProcess || m_nStdin < 0 || !pBuf || nBufLen <= 0)
			return 0;
		ssize_t written;
		do { written = write(m_nStdin, pBuf, (size_t)nBufLen); }
		while (written < 0 && errno == EINTR);
		return written > 0 ? (int)written : 0;
	}

	virtual int GetProcessOutputSize(ProcessHandle_t hProcess)
	{
		if (hProcess != m_hCurrentProcess)
			return 0;
		PumpOutput();
		return m_Output.empty() ? 0 : (int)m_Output.size() + 1;
	}

	virtual int GetProcessOutput(ProcessHandle_t hProcess, char *pBuf, int nBufLen)
	{
		if (hProcess != m_hCurrentProcess || !pBuf || nBufLen <= 0)
			return 0;
		PumpOutput();
		const size_t count = m_Output.size() < (size_t)(nBufLen - 1)
			? m_Output.size() : (size_t)(nBufLen - 1);
		if (count)
		{
			memcpy(pBuf, m_Output.data(), count);
			m_Output.erase(0, count);
		}
		pBuf[count] = 0;
		return (int)count + 1;
	}

	virtual int GetProcessExitCode(ProcessHandle_t hProcess)
	{
		if (hProcess != m_hCurrentProcess)
			return m_nExitCode;
		PollExit();
		return m_bRunning ? -1 : m_nExitCode;
	}

private:
	bool Tokenize(const char *command, std::vector<std::string> &args)
	{
		if (!command)
			return false;
		std::string token;
		bool quoted = false;
		bool escaped = false;
		for (const char *p = command; *p; ++p)
		{
			const char c = *p;
			if (escaped)
			{
				token += c;
				escaped = false;
			}
			else if (c == '\\' && quoted)
				escaped = true;
			else if (c == '"')
				quoted = !quoted;
			else if ((c == ' ' || c == '\t') && !quoted)
			{
				if (!token.empty())
				{
					args.push_back(token);
					token.clear();
				}
			}
			else
				token += c;
		}
		if (quoted || escaped)
			return false;
		if (!token.empty())
			args.push_back(token);
		return true;
	}

	ProcessHandle_t StartArguments(const std::vector<std::string> &args, bool bConnectStdPipes)
	{
		Assert(m_bInitialized);
		if (m_bRunning)
			WaitUntilProcessCompletes(m_hCurrentProcess);
		ClosePipes();
		m_Output.clear();
		m_nExitCode = -1;
		m_nWaitStatus = 0;

		int stdoutPipe[2] = {-1, -1};
		int stdinPipe[2] = {-1, -1};
		if (bConnectStdPipes)
		{
			if (pipe(stdoutPipe) != 0 || pipe(stdinPipe) != 0)
			{
				if (stdoutPipe[0] >= 0) { close(stdoutPipe[0]); close(stdoutPipe[1]); }
				if (stdinPipe[0] >= 0) { close(stdinPipe[0]); close(stdinPipe[1]); }
				return PROCESS_HANDLE_INVALID;
			}
		}

		std::vector<char *> childArgv;
		for (size_t i = 0; i < args.size(); ++i)
			childArgv.push_back(const_cast<char *>(args[i].c_str()));
		childArgv.push_back(NULL);

		const pid_t pid = fork();
		if (pid < 0)
		{
			if (bConnectStdPipes)
			{
				close(stdoutPipe[0]); close(stdoutPipe[1]);
				close(stdinPipe[0]); close(stdinPipe[1]);
			}
			return PROCESS_HANDLE_INVALID;
		}
		if (pid == 0)
		{
			if (bConnectStdPipes)
			{
				dup2(stdinPipe[0], STDIN_FILENO);
				dup2(stdoutPipe[1], STDOUT_FILENO);
				dup2(stdoutPipe[1], STDERR_FILENO);
			}
			if (bConnectStdPipes)
			{
				close(stdoutPipe[0]); close(stdoutPipe[1]);
				close(stdinPipe[0]); close(stdinPipe[1]);
			}
			execvp(childArgv[0], &childArgv[0]);
			_exit(127);
		}

		if (bConnectStdPipes)
		{
			close(stdoutPipe[1]);
			close(stdinPipe[0]);
			m_nStdout = stdoutPipe[0];
			m_nStdin = stdinPipe[1];
			const int flags = fcntl(m_nStdout, F_GETFL, 0);
			if (flags >= 0)
				fcntl(m_nStdout, F_SETFL, flags | O_NONBLOCK);
		}
		m_hCurrentProcess = (ProcessHandle_t)pid;
		m_bRunning = true;
		return m_hCurrentProcess;
	}

	void PollExit()
	{
		if (!m_bRunning)
			return;
		pid_t result;
		do { result = waitpid((pid_t)m_hCurrentProcess, &m_nWaitStatus, WNOHANG); }
		while (result < 0 && errno == EINTR);
		if (result == (pid_t)m_hCurrentProcess)
		{
			m_bRunning = false;
			if (WIFEXITED(m_nWaitStatus))
				m_nExitCode = WEXITSTATUS(m_nWaitStatus);
			else if (WIFSIGNALED(m_nWaitStatus))
				m_nExitCode = 128 + WTERMSIG(m_nWaitStatus);
			else
				m_nExitCode = -1;
		}
	}

	void PumpOutput()
	{
		if (m_nStdout < 0)
			return;
		char buffer[4096];
		for (;;)
		{
			const ssize_t count = read(m_nStdout, buffer, sizeof(buffer));
			if (count > 0)
				m_Output.append(buffer, (size_t)count);
			else if (count < 0 && errno == EINTR)
				continue;
			else
				break;
		}
	}

	void ClosePipes()
	{
		if (m_nStdin >= 0) close(m_nStdin);
		if (m_nStdout >= 0) close(m_nStdout);
		m_nStdin = -1;
		m_nStdout = -1;
	}

	ProcessHandle_t m_hCurrentProcess;
	bool m_bInitialized;
	bool m_bRunning;
	int m_nExitCode;
	int m_nWaitStatus;
	int m_nStdin;
	int m_nStdout;
	std::string m_Output;
};

static CPosixProcessUtils s_PosixProcessUtils;
EXPOSE_SINGLE_INTERFACE_GLOBALVAR(CPosixProcessUtils, IProcessUtils, PROCESS_UTILS_INTERFACE_VERSION, s_PosixProcessUtils);
EXPOSE_SINGLE_INTERFACE_GLOBALVAR(CPosixProcessUtils, IProcessUtils, PROCESS_UTILS_INTERFACE_VERSION_LEGACY, s_PosixProcessUtils);
