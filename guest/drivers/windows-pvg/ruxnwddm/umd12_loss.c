// SPDX-License-Identifier: MIT
//
// A device whose GPU work does not end, or of which that is not known any more:
// dev->removed. The runtime is told, and gives all of the program's fences
// their last value. Without that it would signal them as if the work were done,
// as soon as the queue's kernel context has nothing left to wait for. So every
// DDI call that waits for the GPU tells it before it returns
// (umd12_tell_removed), and a queue does before it goes.

#include "umd12.h"

// dev->loss_told
enum { TELLING = 1, TOLD };

// In a DDI call, with no lock held: tells the runtime once. Only there is
// pfnSetErrorCb known to be allowed. TRUE: the device is removed.
BOOL umd12_report_loss(UMD12_DEVICE *dev)
{
	UINT tries;

	if (!dev || (!umd12_inner_gpu_lost(dev) && !dev->removed))
		return FALSE;
	if (!InterlockedCompareExchange(&dev->loss_told, TELLING, 0)) {
		umd12_error(dev, DXGI_ERROR_DEVICE_REMOVED, "GPU work that did not end");
		InterlockedExchange(&dev->loss_told, TOLD);
	} else {
		// The runtime must know before this call returns, too. Not for
		// ever: it could be this very thread that is telling it.
		for (tries = 0; dev->loss_told == TELLING && tries < 1000; tries++)
			Sleep(1);
	}
	return TRUE;
}

// At the end of a DDI call that waited. Costs nothing on a sound device.
void umd12_tell_removed(UMD12_DEVICE *dev)
{
	if (dev && dev->removed)
		umd12_report_loss(dev);
}

static void APIENTRY loss_work(void *context)
{
	umd12_report_loss(context);
}

static void APIENTRY loss_work_cancelled(void *context)
{
	UNREFERENCED_PARAMETER(context);
}

// From a thread of the driver's own: a program that only waits for its fence
// makes no DDI call that could tell the runtime. A thread of the runtime does
// it then.
void umd12_queue_loss_report(UMD12_DEVICE *dev)
{
	const D3D12DDI_CORELAYER_DEVICECALLBACKS_0062 *core = (const void *)dev->core;
	HRESULT hr = E_NOTIMPL;

	dev->removed = TRUE;
	if (dev->loss_told || InterlockedExchange(&dev->loss_queued, 1))
		return;
	if (dev->adapter && dev->adapter->ddi_version >= D3D12DDI_SUPPORTED_0062 && core &&
	    core->pfnQueueBackgroundProcessingWorkCb)
		hr = core->pfnQueueBackgroundProcessingWorkCb(dev->runtime, loss_work, loss_work_cancelled, dev);
	umd_logf("umd12 device removed, report queued hr=%x", (ULONG64)(ULONG)hr);
}
