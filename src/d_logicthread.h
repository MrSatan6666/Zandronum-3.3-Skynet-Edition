#ifndef __D_LOGICTHREAD_H__
#define __D_LOGICTHREAD_H__

#include <functional>

// Runs a step of the game. Returns false if it still runs on the other thread: until D_StepIsDone,
// nothing but D_DisplayDuringStep may be done, and then D_FinishStep has to be called.
bool D_RunStep (bool last);
void D_CountFrame ();			// has to be called before each frame
void D_DisplayDuringStep ();
bool D_StepIsRunning ();
bool D_WorldIsCopiedEachStep ();
bool D_StepIsDone ();			// also does what it asked for with D_CallOnMainThread
bool D_FinishStep ();			// waits for it if necessary. Returns false if it was only a copy.

// Something else than a step changed the world. Copies it, like after a step.
void D_CopyChangedWorld ();

// For whatever changes things that drawing uses without a copy. A running step waits until the
// current frame is finished, everything else just calls it.
void D_CallOnMainThread (const std::function<void ()> &function);

// By how much the player has turned in commands that aren't in the drawn world yet, because the step
// that has them still runs or comes next.
void D_GetQueuedTurn (int &yaw, int &pitch);

bool D_IsInterpolating ();		// for drawing, instead of r_NoInterpolate

#endif
