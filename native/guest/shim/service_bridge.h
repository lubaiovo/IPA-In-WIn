#pragma once
// Declares a system service that is provided inside the client process.
// Argument: its Mach service name. Returns 0 when the device has no network.
enum { IPAServiceDeclare = 127 };
// configd's network information (nwi_state, version 0x20170601) of the host's
// interfaces with a default route. Arguments: buffer, capacity. Returns the
// size; the state is written when it fits.
enum { IPANetworkInformation = 128 };
// The scene host opens a link of the App on the PC (OpenLinks.m). Arguments: ASCII text of the absolute URL, its
// bytes. Returns 1 when the browser or the mail program is asked to open it.
enum { IPAOpenLink = 142 };
