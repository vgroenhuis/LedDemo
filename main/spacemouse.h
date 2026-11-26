// A 3Dconnexion SpaceMouse (Wireless Bluetooth Edition) paired to the board over Bluetooth LE: six axes and the
// buttons, for the board's page. The board is the central (as a laptop would be), beside its own CloSer service
// (closer_ble) for phones and laptops. HID over GATT, "Just Works" pairing, the bond kept in flash, so the SpaceMouse
// comes back by itself when it wakes up.
//
//   spacemouse_init(on_change);      // before closer_ble_start(): it hooks into the Bluetooth start-up
//   spacemouse_pair();               // look for a SpaceMouse in pairing mode (30 s) and pair with the first one found
//   spacemouse_json(buf, len);       // the state, for the page
#pragma once
#include <stdbool.h>
#include <stddef.h>

// on_change runs (in the Bluetooth task) when anything changes: axes, buttons, connection; keep it short.
void spacemouse_init(void (*on_change)(void));
void spacemouse_pair(void);                 // also stops the search when it runs: then it is "cancel"
void spacemouse_connect_to(const char *addr);   // one of the devices the search found ("aa:bb:cc:dd:ee:ff")
void spacemouse_forget(void);               // disconnect, delete the bond, stop looking for it
int spacemouse_json(char *out, size_t len); // {"state":"connected","name":...,"axes":[x,y,z,rx,ry,rz],"buttons":0,...}
bool spacemouse_connected(void);
int spacemouse_report_map(char *out, size_t len);   // its HID report map in hex (for checking the decoding)
