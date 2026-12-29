/*
 *  Copyright (C) 2019  DigiFennek
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, write to the Free Software
 *  Foundation, Inc., 59 Temple Place - Suite 330, Boston, MA 02111-1307, USA.
 */

#define _CRT_SECURE_NO_WARNINGS
#include "usb.h"
#include "dos_inc.h"
#include "dosbox.h"
#include "winusb.h"
#include "device.h"

#if USB_DEBUG
#include <stdio.h>
#include <stdarg.h>

static CRITICAL_SECTION logLock;
static char logName[MAX_PATH + 20];
static volatile DWORD lastPoll;

// Append a line to USBLOG.TXT, next to the DOSBox program. The file is closed after 
// each line, so nothing gets lost when DOSBox hangs.
void usbLog(const char *Format, ...)
{
	char text[400];
	va_list args;
	SYSTEMTIME t;

	va_start(args, Format);
	vsnprintf(text, sizeof(text) - 1, Format, args);
	text[sizeof(text) - 1] = 0;
	va_end(args);
	if (logName[0] == 0) {
		return;
	}
	EnterCriticalSection(&logLock);
	GetLocalTime(&t);
	FILE *file = fopen(logName, "a");
	if (file) {
		fprintf(file, "%02d:%02d:%02d.%03d [%5u] %s\n", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds,
			(unsigned)GetCurrentThreadId(), text);
		fclose(file);
	}
	LeaveCriticalSection(&logLock);
}

// reports when DOSBox itself stands still
static DWORD WINAPI WatchProc(_In_ LPVOID lpParameter)
{
	bool hangs = false;
	DWORD start = 0;
	for (;;) {
		Sleep(100);
		DWORD last = lastPoll;
		if (last == 0) {
			continue;
		}
		if (!hangs && (LONG)(GetTickCount() - last) > 500) {
			hangs = true;
			start = last;
			usbLog("!!! DOSBox stands still since 500 ms");
		}
		else if (hangs && last != start) {
			hangs = false;
			usbLog("!!! DOSBox runs again after %u ms", (unsigned)(last - start));
		}
	}
	return 0;
}

static void InitLog(void)
{
	InitializeCriticalSection(&logLock);
	DWORD length = GetModuleFileNameA(NULL, logName, MAX_PATH);
	while (length > 0 && logName[length - 1] != '\\') {
		length--;
	}
	strcpy(logName + length, "USBLOG.TXT");
	FILE *file = fopen(logName, "a");
	if (file == NULL) {
		length = GetTempPathA(MAX_PATH, logName);
		strcpy(logName + length, "USBLOG.TXT");
	}
	else {
		fclose(file);
	}
	LOG_MSG("TRANSPUTER: debug log is %s", logName);
	usbLog("---- DOSBox started, " __DATE__ " " __TIME__);
	CreateThread(NULL, 0, WatchProc, NULL, 0, NULL);
}
#endif

static DEVICE_DATA deviceData;
static HANDLE USBThread;
static volatile BOOL USBThreadRunning;
static volatile bool reconnectFlag;
static volatile bool isConnected;

// wakes the thread to look for the TransputerBox at once, and its answer
static HANDLE hTryEvent;
static HANDLE hTriedEvent;

typedef struct
{
	OVERLAPPED Overlapped;
	UCHAR PipeID;
	UCHAR *Buffer;
	DWORD Length;
	DWORD LengthTransferred;
	USB_CALLBACK Callback;
	bool Pending;	// accepted by the driver and not completed yet
} USB_TRANSFER;

// several bulk reads are always pending, so the USB host controller can fetch
// packets back to back. They complete in the order they were submitted.
#define NOF_BULK_IN 32

static USB_TRANSFER BulkInTransfer[NOF_BULK_IN];
static int BulkInIndex;		// oldest pending read
static bool BulkInBlocked;	// oldest read is done, but the receiver has no space
static USB_TRANSFER IntrInTransfer;
static USB_TRANSFER BulkOutTransfer;
static USB_TRANSFER IntrOutTransfer;

#define NOF_EVENTS 4

static HANDLE hEvents[NOF_EVENTS];

// signalled when bulk data has arrived from the TransputerBox
static HANDLE hRxEvent;

static void PrintLastError(const char *Where)
{
	DWORD Error = GetLastError();
	usbLog("%s: error %u", Where, (unsigned)Error);
	SetLastError(Error);
	if (Error == ERROR_GEN_FAILURE && reconnectFlag) {
		return;	// already reported
	}
	if (Error != ERROR_SUCCESS && Error != ERROR_IO_PENDING) {
		LOG_MSG("TRANSPUTER: %s error %i", Where, Error);
	}
	if (Error == ERROR_GEN_FAILURE) {
		reconnectFlag = true;
	}
}

// Check if the driver has accepted a transfer. If not, the device is gone. Such a 
// transfer never completes and its event is never set, so never wait for it.
static void CheckSubmit(USB_TRANSFER* Transfer, BOOL Success, const char* Where)
{
	Transfer->Pending = Success || GetLastError() == ERROR_IO_PENDING;
	if (!Transfer->Pending) {
		PrintLastError(Where);
		reconnectFlag = true;
	}
}

static void SubmitRead(USB_TRANSFER* Transfer)
{
	BOOL success = WinUsb_ReadPipe(deviceData.WinusbHandle, Transfer->PipeID, Transfer->Buffer,
		Transfer->Length, NULL, &Transfer->Overlapped);
	CheckSubmit(Transfer, success, "SubmitRead:WinUsb_ReadPipe");
}

static void DoIntrIn(void)
{
	USB_TRANSFER* Transfer = &IntrInTransfer;
	if (!Transfer->Pending) {
		return;
	}
	if (WinUsb_GetOverlappedResult(deviceData.WinusbHandle, &Transfer->Overlapped, 
		&Transfer->LengthTransferred, FALSE)) {
		Transfer->Callback(Transfer->PipeID, Transfer->LengthTransferred, Transfer->Buffer);
	}
	else {
		if (GetLastError() == ERROR_IO_INCOMPLETE) {
			return;
		}
		PrintLastError("DoIntrIn:WinUsb_GetOverlappedResult");
	}
	Transfer->Pending = false;
	if (!reconnectFlag) {
		SubmitRead(Transfer);
	}
}

static void StartBulkIn(void)
{
	UCHAR RawIO = TRUE;
	if (!WinUsb_SetPipePolicy(deviceData.WinusbHandle, PIPE_ID_BULK_IN, RAW_IO, sizeof(RawIO), &RawIO)) {
		PrintLastError("StartBulkIn:WinUsb_SetPipePolicy");
	}
	BulkInIndex = 0;
	BulkInBlocked = false;
	for (int i = 0; i < NOF_BULK_IN && !reconnectFlag; i++) {
		ResetEvent(BulkInTransfer[i].Overlapped.hEvent);
		SubmitRead(&BulkInTransfer[i]);
	}
}

static bool AnyPending(void)
{
	bool pending = false;
	for (int i = 0; i < NOF_BULK_IN + 3; i++) {
		USB_TRANSFER* Transfer = i < NOF_BULK_IN ? &BulkInTransfer[i] : 
			i == NOF_BULK_IN ? &IntrInTransfer : 
			i == NOF_BULK_IN + 1 ? &BulkOutTransfer : &IntrOutTransfer;
		if (Transfer->Pending && HasOverlappedIoCompleted(&Transfer->Overlapped)) {
			Transfer->Pending = false;
		}
		pending = pending || Transfer->Pending;
	}
	return pending;
}

// Cancel all transfers and close the device. The driver must have released all 
// buffers before they are used again. Only the USB thread waits for that.
static void Disconnect(void)
{
	isConnected = false;
	usbLog("Disconnect: box is gone = %d", reconnectFlag);
	if (AnyPending()) {
		usbLog("CancelIo ...");
		BOOL success = CancelIo(deviceData.DeviceHandle);
		usbLog("CancelIo done, result %d", success);
		if (!reconnectFlag) {
			usbLog("WinUsb_AbortPipe ...");
			WinUsb_AbortPipe(deviceData.WinusbHandle, PIPE_ID_BULK_IN);
			WinUsb_AbortPipe(deviceData.WinusbHandle, PIPE_ID_INTR_IN);
			WinUsb_AbortPipe(deviceData.WinusbHandle, PIPE_ID_BULK_OUT);
			WinUsb_AbortPipe(deviceData.WinusbHandle, PIPE_ID_INTR_OUT);
			usbLog("WinUsb_AbortPipe done");
		}
		usbLog("wait for pending transfers ...");
		for (int i = 0; i < 500 && AnyPending(); i++) {
			Sleep(1);
		}
		usbLog("wait done, still pending = %d", AnyPending());
	}
	usbLog("CloseDevice ...");
	CloseDevice(&deviceData);
	usbLog("CloseDevice done");
	while (AnyPending() && USBThreadRunning) {
		Sleep(10);
	}
}

// handle the oldest bulk read, returns false if it is not completed or not accepted
static bool DoBulkIn(void)
{
	USB_TRANSFER* Transfer = &BulkInTransfer[BulkInIndex];
	if (!Transfer->Pending) {
		return false;
	}
	if (WinUsb_GetOverlappedResult(deviceData.WinusbHandle, &Transfer->Overlapped, &Transfer->LengthTransferred, FALSE)) {
		if (Transfer->LengthTransferred > 0) {
			if (Transfer->Callback(Transfer->PipeID, Transfer->LengthTransferred, Transfer->Buffer) == 0) {
				// no space: keep the data and try again later. As no new reads are 
				// submitted, this will finally stop the transputer link.
				BulkInBlocked = true;
				return false;
			}
			SetEvent(hRxEvent);
		}
	}
	else {
		if (GetLastError() == ERROR_IO_INCOMPLETE) {
			return false;
		}
		PrintLastError("DoBulkIn:WinUsb_GetOverlappedResult");
	}
	BulkInBlocked = false;
	Transfer->Pending = false;
	if (!reconnectFlag) {
		SubmitRead(Transfer);
	}
	BulkInIndex = (BulkInIndex + 1) % NOF_BULK_IN;
	return true;
}

static void DoOutTransfer(USB_TRANSFER* Transfer)
{
	if (Transfer->Pending) {
		if (!WinUsb_GetOverlappedResult(deviceData.WinusbHandle, &Transfer->Overlapped,
			&Transfer->LengthTransferred, FALSE)) {
			if (GetLastError() == ERROR_IO_INCOMPLETE) {
				return;
			}
			PrintLastError("DoOutTransfer:WinUsb_GetOverlappedResult");
		}
		Transfer->Pending = false;
	}
	if (reconnectFlag) {
		return;
	}
	DWORD Length = Transfer->Callback(Transfer->PipeID, Transfer->Length, Transfer->Buffer);
	if (Length) {
		BOOL success = WinUsb_WritePipe(deviceData.WinusbHandle, Transfer->PipeID, Transfer->Buffer,
			Length, NULL, &Transfer->Overlapped);
		CheckSubmit(Transfer, success, "DoOutTransfer:WinUsb_WritePipe");
	}
}

// transfer data until the TransputerBox is unplugged or DOSBox is closed
static void TransferData(void)
{
	while (USBThreadRunning && !reconnectFlag) {
		if (BulkInBlocked) {
			DoBulkIn();
		}
		// bulk in is the last event: it must not delay the others under load
		hEvents[3] = BulkInTransfer[BulkInIndex].Overlapped.hEvent;
		DWORD dwObject = WaitForMultipleObjects(BulkInBlocked ? NOF_EVENTS - 1 : NOF_EVENTS, hEvents, 
			FALSE, BulkInBlocked ? 1 : 10);
		switch (dwObject) {
		case WAIT_OBJECT_0 + 0:
			// data that has arrived before the status must be handled before it,
			// the status may confirm a reset
			for (int i = 0; i < NOF_BULK_IN && DoBulkIn(); i++);
			DoIntrIn();
			break;
		case WAIT_OBJECT_0 + 1:
			DoOutTransfer(&BulkOutTransfer);
			break;
		case WAIT_OBJECT_0 + 2:
			DoOutTransfer(&IntrOutTransfer);
			break;
		case WAIT_OBJECT_0 + 3:
			DoBulkIn();
			break;
		}
	}
}

// Opening and closing the device may take a while or even block, when it is just 
// being plugged in or out. So this thread does it all, DOSBox itself never waits.
static DWORD WINAPI ThreadProc(_In_ LPVOID lpParameter)
{
	HRESULT lastError = S_OK;

	while (USBThreadRunning) {
		BOOL noDevice = FALSE;
		if (lastError == S_OK) {
			usbLog("look for the box ...");
		}
		DWORD start = GetTickCount();
		HRESULT hr = OpenDevice(&deviceData, &noDevice);
		DWORD time = GetTickCount() - start;
		if (SUCCEEDED(hr) || hr != lastError || time > 100) {
			usbLog("OpenDevice: HRESULT 0x%x, no device = %d, took %u ms", (unsigned)hr, noDevice, (unsigned)time);
		}
		if (SUCCEEDED(hr)) {
			reconnectFlag = false;
			StartBulkIn();
			if (!reconnectFlag) {
				SubmitRead(&IntrInTransfer);
			}
			if (!reconnectFlag) {
				isConnected = true;
				usbLog("connected");
				lastError = S_OK;
				LOG_MSG("TRANSPUTER: connected");
				SetEvent(hTriedEvent);
				TransferData();
				if (reconnectFlag) {
					LOG_MSG("TRANSPUTER: disconnected");
				}
			}
			Disconnect();
		}
		else if (hr != lastError) {
			// report it only once
			lastError = hr;
			if (noDevice) {
				LOG_MSG("TRANSPUTER: not connected or driver not installed");
			}
			else {
				LOG_MSG("TRANSPUTER: not connected, HRESULT 0x%x", hr);
			}
		}
		SetEvent(hTriedEvent);
		if (USBThreadRunning) {
			WaitForSingleObject(hTryEvent, 1000);
		}
	}
	return 0;
}

static HANDLE InitTransfer(USB_TRANSFER *Transfer, USB_CALLBACK Callback, UCHAR PipeID, ULONG Length)
{
	ZeroMemory(Transfer, sizeof(USB_TRANSFER));
	Transfer->Overlapped.hEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
	Transfer->Callback = Callback;
	Transfer->PipeID = PipeID;
	Transfer->Length = Length;
	Transfer->Buffer = (UCHAR*)malloc(Length);
	return Transfer->Overlapped.hEvent;
}

bool usbIsConnected(void)
{
	return isConnected && !reconnectFlag;
}

void usbDisconnect(void)
{
	if (USBThreadRunning) {
		usbLog("DOSBox ends");
		USBThreadRunning = FALSE;
		SetEvent(hTryEvent);
		if (WaitForSingleObject(USBThread, 3000) != WAIT_OBJECT_0) {
			LOG_MSG("TRANSPUTER: USB thread does not end");
		}
		CloseHandle(USBThread);
	}
	isConnected = false;
}

// call this regularly, returns true if the TransputerBox was plugged in or out 
// since the last call. Never waits.
bool usbPoll(void)
{
	static bool wasConnected = false;
#if USB_DEBUG
	lastPoll = GetTickCount() | 1;
#endif
	if (usbIsConnected() == wasConnected) {
		return false;
	}
	wasConnected = !wasConnected;
	return true;
}

void usbSignalPipe(UCHAR PipeID)
{
	if (USBThreadRunning && !usbIsConnected()) {
		// maybe it was plugged in just now
		ResetEvent(hTriedEvent);
		SetEvent(hTryEvent);
		usbLog("usbSignalPipe %d: not connected, wait ...", PipeID);
		DWORD result = WaitForSingleObject(hTriedEvent, 300);
		usbLog("usbSignalPipe %d: result %u, connected = %d", PipeID, (unsigned)result, usbIsConnected());
	}

	switch (PipeID) {
	case PIPE_ID_BULK_OUT:
		SetEvent(hEvents[1]);
		break;
	case PIPE_ID_INTR_OUT:
		SetEvent(hEvents[2]);
		break;
	}
}

// wait until new bulk data has arrived, returns false on timeout
bool usbWaitRx(DWORD timeout_ms)
{
	return WaitForSingleObject(hRxEvent, timeout_ms) == WAIT_OBJECT_0;
}

void usbInit(USB_CALLBACK callback)
{
#if USB_DEBUG
	InitLog();
#endif
	hRxEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
	memset(&deviceData, 0, sizeof(deviceData));

	hEvents[0] = InitTransfer(&IntrInTransfer, callback, PIPE_ID_INTR_IN, 4);
	hEvents[1] = InitTransfer(&BulkOutTransfer, callback, PIPE_ID_BULK_OUT, 512);
	hEvents[2] = InitTransfer(&IntrOutTransfer, callback, PIPE_ID_INTR_OUT, 4);
	for (int i = 0; i < NOF_BULK_IN; i++) {
		// one packet per read, see StartBulkIn
		InitTransfer(&BulkInTransfer[i], callback, PIPE_ID_BULK_IN, 64);
	}

	hTryEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
	hTriedEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
	USBThreadRunning = TRUE;
	USBThread = CreateThread(NULL, 0, ThreadProc, NULL, 0, NULL);
	if (USBThread == NULL) {
		USBThreadRunning = FALSE;
		LOG_MSG("TRANSPUTER: error creating thread");
		return;
	}
	// programs in autoexec may need it at once
	WaitForSingleObject(hTriedEvent, 3000);
}
