/*
** d_logicthread.cpp
** Runs the game on another thread than the one that draws
**
*/

#include <math.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>

#include "d_logicthread.h"
#include "c_console.h"
#include "c_cvars.h"
#include "c_dispatch.h"
#include "cl_demo.h"
#include "cl_main.h"
#include "d_event.h"
#include "d_net.h"
#include "d_player.h"
#include "doomstat.h"
#include "g_game.h"
#include "g_level.h"
#include "i_system.h"
#include "menu/menu.h"
#include "network.h"
#include "r_drawworld.h"
#include "r_utility.h"
#include "templates.h"
#include "textures/textures.h"
#include "v_video.h"

// [Karto] While a step runs, drawing goes on with a copy of the world before it. What's drawn is always late
// by the length of a step, because otherwise movement would stop until it's finished.
CVAR (Bool, cl_logicthread, false, CVAR_ARCHIVE | CVAR_GLOBALCONFIG)

EXTERN_CVAR (Bool, cl_capfps)

extern bool setmodeneeded, setsizeneeded, ToggleFullscreen;
extern int currentrenderer;
extern gamestate_t wipegamestate;


namespace
{

const double MAXDELAY = 20;			// ms
const double MINSTEP = 4;			// Shorter ones gain no speed, and the picture is always a bit late with the thread.
const double TIC = 1000. / TICRATE;
const int SWITCHTICS = TICRATE * 2;

std::mutex Lock;
std::condition_variable Wake, Finished;
std::atomic<bool> Done;
bool Go;
bool OnlyCopy;
bool Running;						// Only for the main thread
bool Quitting;
std::exception_ptr Error;
const std::function<void ()> *Call;		// what the step wants to have done on the main thread
std::exception_ptr CallError;
bool Calling;						// the main thread does that right now
struct FQuitting {};				// ends a step that waits for a call that doesn't return
thread_local bool OnLogicThread;
std::thread *Thread;

double StepStart;					// of the last step
double DrawnStart;					// of the one that's drawn
double Delay;
int StartTic, DrawnTic;
int NextCommand;					// the first one that the drawn world doesn't have yet

double StepTime, FrameTime;			// averages
double LastFrame, MainStepTime;
bool Useful;
int UsefulTics;

double Now ()
{
	return std::chrono::duration<double, std::milli> (std::chrono::steady_clock::now ().time_since_epoch ()).count ();
}

void AddStepTime (double time)
{
	StepTime += (time - StepTime) * 0.1;
}

// Each step takes at least a frame during it and one after it. If there's no time for both, as with 60 fps,
// some steps couldn't be shown.
bool IsThreadUseful ()
{
	if (StepTime < MINSTEP) return false;
	if (StepTime > TIC * 0.7) return FrameTime < StepTime * 0.25;
	return (ceil (StepTime / FrameTime) + 1) * FrameTime < TIC * 0.95;
}

void CheckUsefulness ()
{
	UsefulTics = clamp (UsefulTics + (IsThreadUseful () ? 1 : -1), 0, SWITCHTICS);
	if (UsefulTics == 0) Useful = false;
	else if (UsefulTics == SWITCHTICS) Useful = true;
}

void ThreadLoop ()
{
	OnLogicThread = true;
	for (;;)
	{
		{
			std::unique_lock<std::mutex> lock (Lock);
			Wake.wait (lock, [] { return Go || Quitting; });
			if (Quitting) return;
			Go = false;
		}
		const double start = Now ();
		try
		{
			if (!OnlyCopy) G_Ticker ();
			if (gamestate == GS_LEVEL) R_CopyWorld ();
		}
		catch (...)
		{
			Error = std::current_exception ();
		}
		{
			std::lock_guard<std::mutex> lock (Lock);
			if (!OnlyCopy) AddStepTime (Now () - start);
			Done = true;
		}
		Finished.notify_one ();
	}
}

void DoCall (std::unique_lock<std::mutex> &lock)
{
	const std::function<void ()> *const call = Call;
	if (call == NULL) return;
	lock.unlock ();
	Calling = true;
	try
	{
		(*call) ();
	}
	catch (...)
	{
		CallError = std::current_exception ();
	}
	Calling = false;
	lock.lock ();
	Call = NULL;
	Wake.notify_one ();
}

void WaitForStep ()
{
	std::unique_lock<std::mutex> lock (Lock);
	while (!Done)
	{
		Finished.wait (lock, [] { return Done || Call != NULL; });
		DoCall (lock);
	}
}

void StopThread ()
{
	if (Thread == NULL || OnLogicThread) return;
	// What the step has called can be what quits the game.
	if (Running && !Calling) WaitForStep ();
	{
		std::lock_guard<std::mutex> lock (Lock);
		Quitting = true;
	}
	Wake.notify_one ();
	Thread->join ();
	delete Thread;
	Thread = NULL;
	Running = false;
}

// If the world is copied after each step, even if that runs on the main thread. That way nothing
// jumps when a menu is opened.
bool WantsCopies ()
{
	return cl_logicthread && Useful && std::thread::hardware_concurrency () > 2 && currentrenderer != 0 && !cl_capfps &&
		NETWORK_GetState () != NETSTATE_SERVER && !demoplayback && !CLIENTDEMO_IsPlaying () && !singletics;
}

bool IsClientReady ()
{
	return CLIENT_GetConnectionState () == CTS_ACTIVE && viewactive && level.maptime != 0 && !CLIENT_GetServerLagging () &&
		!CLIENT_GetClientLagging () && !CLIENT_GetFullUpdateIncomplete () && CLIENT_CanRecoverPackets ();
}

bool CanUseThread ()
{
	player_t &player = players[consoleplayer];
	return R_WorldIsCopied () && R_CanCopyWorld () && (NETWORK_GetState () != NETSTATE_CLIENT || IsClientReady ()) && gamestate == GS_LEVEL && wipegamestate == GS_LEVEL && gameaction == ga_nothing &&
		!C_IsCommandWaiting () && !paused && menuactive == MENU_Off && ConsoleState == c_up && !automapactive && !r_NoInterpolate &&
		!setmodeneeded && !setsizeneeded && !ToggleFullscreen && player.mo != NULL && player.camera != NULL &&
		!(player.cheats & CF_CHASECAM) && player.playerstate == PST_LIVE;
}

void StartThread (bool copy)
{
	if (Thread == NULL)
	{
		Thread = new std::thread (ThreadLoop);
		atterm (StopThread);
	}
	OnlyCopy = copy;
	Running = true;
	Done = false;
	{
		std::lock_guard<std::mutex> lock (Lock);
		Go = true;
	}
	Wake.notify_one ();
}

void ShowStep ()
{
	Delay = clamp (Now () - StepStart + 0.5, Delay * 0.95, MAXDELAY);
	DrawnStart = StepStart;
	DrawnTic = StartTic;
	NextCommand = gametic + 1;
	R_ShowCopiedWorld ();
}

} // namespace

//==========================================================================
//
//
//
//==========================================================================

bool D_RunStep (bool last)
{
	R_KeepDrawnPlayers ();
	StepStart = Now ();
	StartTic = I_GetTime (false);
	CheckUsefulness ();
	if (last && WantsCopies () && CanUseThread ())
	{
		// Drawing can add textures meanwhile, and the step must still find the others.
		TexMan.Reserve ();
		StartThread (false);
		return false;
	}

	G_Ticker ();
	if (last && WantsCopies () && gamestate == GS_LEVEL && R_CanCopyWorld ())
	{
		R_CopyWorld ();
		ShowStep ();
	}
	else if (last && R_WorldIsCopied ()) R_UseOriginalWorld ();
	const double time = Now () - StepStart;
	AddStepTime (time);
	MainStepTime += time;
	return true;
}

void D_CountFrame ()
{
	const double now = Now (), time = now - LastFrame;
	// A frame limit makes up for the time of a step, so the frames without one tell more, if there are any.
	if (MainStepTime == 0 || time > TIC) FrameTime += (MIN (time - MainStepTime, TIC) - FrameTime) * 0.05;
	LastFrame = now;
	MainStepTime = 0;
}

bool D_WorldIsCopiedEachStep () { return WantsCopies (); }
bool D_StepIsRunning () { return Running; }

bool D_StepIsDone ()
{
	if (Done) return true;
	std::unique_lock<std::mutex> lock (Lock);
	DoCall (lock);
	return Done;
}

void D_CallOnMainThread (const std::function<void ()> &function)
{
	if (!OnLogicThread)
	{
		function ();
		return;
	}
	{
		std::unique_lock<std::mutex> lock (Lock);
		Call = &function;
		Finished.notify_one ();
		Wake.wait (lock, [] { return Call == NULL || Quitting; });
		if (Quitting) throw FQuitting ();
	}
	if (CallError)
	{
		const std::exception_ptr error = CallError;
		CallError = NULL;
		std::rethrow_exception (error);
	}
}

bool D_FinishStep ()
{
	if (!Running) return false;
	WaitForStep ();
	Running = false;
	if (Error)
	{
		const std::exception_ptr error = Error;
		Error = NULL;
		std::rethrow_exception (error);
	}
	if (gamestate != GS_LEVEL || !R_CanCopyWorld ()) R_UseOriginalWorld ();
	else if (OnlyCopy) R_ShowCopiedWorld ();
	else ShowStep ();
	return !OnlyCopy;
}

void D_CopyChangedWorld ()
{
	if (!R_WorldIsCopied () || !WantsCopies () || gamestate != GS_LEVEL || !R_CanCopyWorld ()) return;
	R_KeepDrawnPlayers ();
	if (CanUseThread ())
	{
		StartThread (true);
		return;
	}
	R_CopyWorld ();
	R_ShowCopiedWorld ();
}

void D_GetQueuedTurn (int &yaw, int &pitch)
{
	yaw = pitch = 0;
	if (!R_WorldIsCopied ()) return;
	for (int i = MAX (NextCommand, maketic - LOCALCMDTICS); i < maketic; i++)
	{
		const usercmd_t &cmd = localcmds[i % LOCALCMDTICS].ucmd;
		yaw += cmd.yaw << 16;
		pitch += cmd.pitch << 16;
	}
}

bool D_IsInterpolating ()
{
	// The step turns it off at first.
	return Running || !r_NoInterpolate;
}

//==========================================================================
//
// The time for drawing
//
//==========================================================================

int R_DrawnTic ()
{
	return R_WorldIsCopied () ? DrawnTic : I_GetTime (false);
}

fixed_t R_DrawnTicFrac ()
{
	const fixed_t frac = I_GetTimeFrac (&r_FrameTime);
	if (!R_WorldIsCopied ()) return frac;
	return fixed_t (clamp ((Now () - DrawnStart - Delay) * TICRATE / 1000., 0., 1.) * FRACUNIT);
}
