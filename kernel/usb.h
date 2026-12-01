#ifndef RVOS_USB_H
#define RVOS_USB_H

#include "types.h"

void usb_init(void);
/* idle is non-zero when the desktop has nothing to repaint, which is the only
   time a port scan (and its port resets) is allowed to run. */
void usb_poll(int idle);
int  usb_present(void);

#endif
