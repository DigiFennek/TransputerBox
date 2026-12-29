/*
 *  Copyright (C) 2002-2010  DigiFennek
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

#include "dosbox.h"
#include "shell.h"
#include "setup.h"
#include "timer.h"
#include "fifo.h"
#include "usb.h"

#include "iusb004.h"
#include "iusb008.h"

static uint8_t rx_buffer[65536];
static uint8_t tx_buffer[65536];

static fifo_t rx_fifo;
static fifo_t tx_fifo;

static bool error_flag = false;
static volatile bool stop_flag = false;

// set until the transputer usb interface has confirmed the reset
static volatile bool reset_flag = false;

static uint32_t usb_intr_status;
static uint32_t link_speed;

enum
{
	usb_intr_stop = 0x01,
	usb_intr_reset = 0x02,
	usb_intr_analyse = 0x04,
	usb_intr_error = 0x08,
	usb_intr_speed_10Mb = 0x10,
	usb_intr_speed_20Mb = 0x20,
};

static void handleUsbIntrIn(Bitu byte_count, Bit8u* buffer)
{
	if (byte_count == 4) {
		uint32_t status = *(uint32_t*)buffer;
		if (status & usb_intr_stop) {
			if (!stop_flag) {
				stop_flag = true;
				LOG_MSG("TRANSPUTER: stop_flag = true");
			}
		}
		else {
			if (reset_flag) {
				// remove old data that has slipped in while the fifo was flushed
				fifo_flush(&rx_fifo);
				reset_flag = false;
			}
			if (stop_flag) {
				stop_flag = false;
				LOG_MSG("TRANSPUTER: stop_flag = false");
				usbSignalPipe(PIPE_ID_BULK_OUT);
			}
		}
		if (status & usb_intr_error) {
			if (!error_flag) {
				error_flag = true;
				LOG_MSG("TRANSPUTER: error_flag = true");
			}
		}
		else {
			if (error_flag) {
				error_flag = false;
				LOG_MSG("TRANSPUTER: error_flag = false");
			}
		}
	}
}

static DWORD usbCallback(UCHAR PipeID, DWORD byte_count, UCHAR* buffer)
{
	switch (PipeID) {
	case PIPE_ID_BULK_IN:
		if (reset_flag) {
			// drop old data that was sent before the reset
			break;
		}
		if ((DWORD)fifo_space(&rx_fifo) < byte_count) {
			// not accepted, will be called again with the same data
			return 0;
		}
		fifo_enq(&rx_fifo, (uint8_t*)buffer, byte_count);
		break;
	case PIPE_ID_INTR_IN:
		handleUsbIntrIn(byte_count, buffer);
		break;
	case PIPE_ID_BULK_OUT:
		if (!stop_flag) {
			byte_count = fifo_deq(&tx_fifo, buffer, byte_count);
		}
		else {
			byte_count = 0;
		}
		break;
	case PIPE_ID_INTR_OUT:
		if (usb_intr_status) {
			*(uint32_t*)buffer = usb_intr_status;
			usb_intr_status = 0;
		}
		else {
			byte_count = 0;
		}
		break;
	}
	return byte_count;
}

static void resetTransputer(bool analyse)
{
	std::string Value;
	DOS_Shell Shell;
	if (Shell.GetEnvStr("LINKSPEED", Value)) {
		if (Value == "LINKSPEED=10") {
			link_speed = usb_intr_speed_10Mb;
		}
		if (Value == "LINKSPEED=20") {
			link_speed = usb_intr_speed_20Mb;
		}
	}

	// will be cleared by the transputer usb interface
	stop_flag = true;
	reset_flag = true;

	fifo_flush(&rx_fifo);
	fifo_flush(&tx_fifo);

	if (analyse) {
		usb_intr_status = usb_intr_analyse | link_speed;
		usbSignalPipe(PIPE_ID_INTR_OUT);
	}
	else {
		usb_intr_status = usb_intr_reset | link_speed;
		usbSignalPipe(PIPE_ID_INTR_OUT);
	}
}

static bool driverCallback(UCHAR Opcode)
{
	switch(Opcode) {
	case 'R':
		resetTransputer(false);
		break;
	case 'A':
		resetTransputer(true);
		break;
	case 'E':
		return error_flag;
	case 'S':
		return stop_flag;
	case 'W':
		usbSignalPipe(PIPE_ID_BULK_OUT);
		break;
	}
	return false;
}

void GFX_SetTitle(Bit32s cycles, Bits frameskip, bool paused);

// show in the window title if the TransputerBox is plugged in or not
static void updateTitle(void)
{
	if (usbPoll()) {
		usbLog("set title, connected = %d ...", usbIsConnected());
		GFX_SetTitle(-1, -1, false);
		usbLog("set title done");
	}
}

class Transputer :public Module_base
{
private:
	virtual_IUSB004* virtual_iusb004;
	virtual_IUSB008* virtual_iusb008;

public:
	Transputer(Section* configuration) :Module_base(configuration)
	{
		fifo_init(&rx_fifo, rx_buffer, sizeof(rx_buffer));
		fifo_init(&tx_fifo, tx_buffer, sizeof(tx_buffer));

		virtual_iusb004 = new virtual_IUSB004(&rx_fifo, &tx_fifo, driverCallback);
		virtual_iusb008 = new virtual_IUSB008(&rx_fifo, &tx_fifo, driverCallback);

		usbInit(usbCallback);
		TIMER_AddTickHandler(updateTitle);
	}

	~Transputer()
	{
		TIMER_DelTickHandler(updateTitle);
		usbDisconnect();

		delete virtual_iusb004;
		delete virtual_iusb008;
	}
};

static Transputer* transputer = NULL;

void TRANSPUTER_Destroy(Section* sec) {
	delete transputer;
}

void TRANSPUTER_Init(Section* sec) {
	transputer = new Transputer(sec);
	sec->AddDestroyFunction(&TRANSPUTER_Destroy, true);
}
