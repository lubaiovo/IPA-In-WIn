#pragma once
// Declares a system service that is provided inside the client process.
// Argument: its Mach service name. Returns 0 when the device has no network.
enum { IPAServiceDeclare = 127 };
// configd's network information (nwi_state, version 0x20170601) of the host's
// interfaces with a default route. Arguments: buffer, capacity. Returns the
// size; the state is written when it fits.
enum { IPANetworkInformation = 128 };
