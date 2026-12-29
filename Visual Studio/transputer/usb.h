#include "stdint.h"
#include "stdbool.h"
#include <Windows.h>

#define PIPE_ID_BULK_OUT	1
#define PIPE_ID_INTR_OUT	2
#define PIPE_ID_BULK_IN		129
#define PIPE_ID_INTR_IN		130

// 1: write a debug log to USBLOG.TXT, next to the DOSBox program
#define USB_DEBUG 0

#if USB_DEBUG
void usbLog(const char *Format, ...);
#else
#define usbLog(...) ((void)0)
#endif

typedef DWORD (*USB_CALLBACK)(UCHAR PipeID, DWORD byte_count, UCHAR* buffer);

void usbDisconnect(void);
bool usbPoll(void);
bool usbIsConnected(void);
void usbSignalPipe(UCHAR PipeID);
bool usbWaitRx(DWORD timeout_ms);
void usbInit(USB_CALLBACK callback);
