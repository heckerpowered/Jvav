#define _KERNEL_MODE 1
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000010
#define UNICODE
#define _UNICODE
#define NDIS_SUPPORT_NDIS6 1
#define NDIS630 1
#include <ntifs.h>
#include <fltkernel.h>
#include <ndis.h>
#include <ntddk.h>
#include <wmilib.h>
#include <usb.h>
#include <usbdlib.h>
#include <wdf.h>
