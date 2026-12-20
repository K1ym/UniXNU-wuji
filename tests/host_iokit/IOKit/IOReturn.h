#ifndef WUJI_HOST_IORETURN_H
#define WUJI_HOST_IORETURN_H
#include <stdint.h>
typedef int32_t IOReturn;
#define kIOReturnSuccess     ((IOReturn)0)
#define kIOReturnError       ((IOReturn)-1)
#define kIOReturnBadArgument ((IOReturn)-536870206)
#define kIOReturnNotReady    ((IOReturn)-536870184)
#define kIOReturnBusy        ((IOReturn)-536870187)
#define kIOReturnTimeout     ((IOReturn)-536870186)
#define kIOReturnUnsupported ((IOReturn)-536870201)
#define kIOReturnNoMemory    ((IOReturn)-536870211)
#define kIOReturnNoResources ((IOReturn)-536870210)
#define kIOReturnIOError     ((IOReturn)-536870198)
#define kIOReturnNotResponding ((IOReturn)-536870163)
#endif
