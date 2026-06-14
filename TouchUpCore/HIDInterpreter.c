//
//  HIDInterpreter.c
//  Touch Up Core
//
//  Created by Sebastian Hueber on 03.02.23.
//

#include "HIDInterpreter.h"
#include "TUCTouchInputManager-C.h"

#include <mach/mach_port.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/hid/IOHIDManager.h>

#include <CoreGraphics/CoreGraphics.h>
#include <stdarg.h>
#include <time.h>

#pragma mark - Diagnostics

static void TUCHIDLog(const char *format, ...) {
    char path[PATH_MAX];
    const char *tmp = getenv("TMPDIR");
    if (tmp && tmp[0] != '\0') {
        snprintf(path, sizeof(path), "%stouch-up-hid.log", tmp);
    } else {
        snprintf(path, sizeof(path), "/tmp/touch-up-hid.log");
    }

    FILE *file = fopen(path, "a");
    if (!file) return;

    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char timestamp[32];
    strftime(timestamp, sizeof(timestamp), "%Y-%m-%d %H:%M:%S", &tm);

    fprintf(file, "%s [HID] ", timestamp);

    va_list args;
    va_start(args, format);
    vfprintf(file, format, args);
    va_end(args);

    fprintf(file, "\n");
    fclose(file);
}

static void TUCHIDLogCFString(CFStringRef value, char *buffer, size_t length) {
    if (!value || length == 0) return;
    if (!CFStringGetCString(value, buffer, length, kCFStringEncodingUTF8)) {
        snprintf(buffer, length, "<unreadable>");
    }
}

#pragma mark - Per-Device State

#define kMaxTouchscreens 4

typedef struct {
    IOHIDDeviceRef          device;     // unique identity of this HID interface
    uint32_t                locationID; // shared across interfaces of the same USB device
    CFIndex                 contactCollectionCount; // how many real multitouch contacts this interface reports
    Boolean                 isActive;
    Boolean                 seized;     // whether we hold an exclusive (seized) open on this device

    IOHIDQueueRef           queue;
    Boolean                 areElementRefsSet;
    
    IOHIDElementRef         applicationCollectionElement;
    IOHIDElementRef         scanTimeElement;
    CFMutableArrayRef       touchCollectionElements;
    
    /**
     stores values for the touch collections: cookie -> latest value
     in hybrid mode (especially if order of touches moves) this data has to be set to last state per collection element receiving touches now
     */
    CFMutableDictionaryRef  storedInputValues;
    
    CFMutableArrayRef       contactIdentifiers;
    
    CFIndex                 contactCount;
    CFIndex                 hybridOffset;
    Boolean                 touchscreenUsesHybridMode;
} HIDDeviceState;

typedef struct {
    IOHIDDeviceRef          device;
    uint32_t                locationID;
    Boolean                 isActive;
    Boolean                 seized;
} HIDAuxiliaryDeviceState;

static HIDDeviceState gDevices[kMaxTouchscreens];
static int gDeviceCount = 0;

#define kMaxAuxiliaryDevices 8
static HIDAuxiliaryDeviceState gAuxiliaryDevices[kMaxAuxiliaryDevices];
static int gAuxiliaryDeviceCount = 0;

#pragma mark - Global variables

static void* gTouchManager;

static CFRunLoopRef gRunLoopRef;

static IOHIDManagerRef gHidManager;

// When true, accepted touch interfaces are opened exclusively (seized) so macOS and other
// apps no longer receive their events — Touch Up becomes the sole handler. Opt-in.
static Boolean gSeizeTouchDevices = false;


#pragma mark - Device State Management


// State is keyed by the IOHIDDeviceRef, not the locationID: a combo digitizer presents
// several HID interfaces that all share one locationID, so the device ref is the only
// reliable per-interface identity.
HIDDeviceState* DeviceStateForRef(IOHIDDeviceRef device) {
    for (int i = 0; i < gDeviceCount; i++) {
        if (gDevices[i].isActive && gDevices[i].device == device) {
            return &gDevices[i];
        }
    }
    return NULL;
}

// Returns the single interface we've accepted as *the* touchscreen for this locationID
// (the one with the most contact collections), or NULL if none is registered yet.
HIDDeviceState* RegisteredDeviceForLocationID(uint32_t locationID) {
    for (int i = 0; i < gDeviceCount; i++) {
        if (gDevices[i].isActive && gDevices[i].locationID == locationID) {
            return &gDevices[i];
        }
    }
    return NULL;
}

static int DevicePropertyInt(IOHIDDeviceRef dev, CFStringRef key) {
    CFNumberRef ref = IOHIDDeviceGetProperty(dev, key);
    int value = 0;
    if (ref) {
        CFNumberGetValue(ref, kCFNumberIntType, &value);
    }
    return value;
}

static int DeviceUsagePage(IOHIDDeviceRef dev) {
    int usagePage = DevicePropertyInt(dev, CFSTR(kIOHIDDeviceUsagePageKey));
    if (usagePage == 0) {
        usagePage = DevicePropertyInt(dev, CFSTR(kIOHIDPrimaryUsagePageKey));
    }
    return usagePage;
}

static int DeviceUsage(IOHIDDeviceRef dev) {
    int usage = DevicePropertyInt(dev, CFSTR(kIOHIDDeviceUsageKey));
    if (usage == 0) {
        usage = DevicePropertyInt(dev, CFSTR(kIOHIDPrimaryUsageKey));
    }
    return usage;
}

static Boolean DeviceMatchesVendorProduct(IOHIDDeviceRef dev, int vendorID, int productID) {
    return DevicePropertyInt(dev, CFSTR(kIOHIDVendorIDKey)) == vendorID &&
           DevicePropertyInt(dev, CFSTR(kIOHIDProductIDKey)) == productID;
}

static Boolean DeviceIsILITEKTP(IOHIDDeviceRef dev) {
    return DeviceMatchesVendorProduct(dev, 0x222a, 0x0001);
}

static Boolean DeviceIsMouseInterface(IOHIDDeviceRef dev) {
    return DeviceUsagePage(dev) == kHIDPage_GenericDesktop &&
           DeviceUsage(dev) == kHIDUsage_GD_Mouse;
}

static void LogDeviceSummary(IOHIDDeviceRef dev, uint32_t locationID, CFIndex contactCount) {
    char product[128] = "";
    char manufacturer[128] = "";
    TUCHIDLogCFString(IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDProductKey)), product, sizeof(product));
    TUCHIDLogCFString(IOHIDDeviceGetProperty(dev, CFSTR(kIOHIDManufacturerKey)), manufacturer, sizeof(manufacturer));

    TUCHIDLog("matched device product=\"%s\" manufacturer=\"%s\" vendor=0x%04x productID=0x%04x usagePage=%d usage=%d primaryUsagePage=%d primaryUsage=%d location=0x%08x contacts=%ld",
              product,
              manufacturer,
              DevicePropertyInt(dev, CFSTR(kIOHIDVendorIDKey)),
              DevicePropertyInt(dev, CFSTR(kIOHIDProductIDKey)),
              DeviceUsagePage(dev),
              DeviceUsage(dev),
              DevicePropertyInt(dev, CFSTR(kIOHIDPrimaryUsagePageKey)),
              DevicePropertyInt(dev, CFSTR(kIOHIDPrimaryUsageKey)),
              locationID,
              contactCount);
}

HIDAuxiliaryDeviceState* AuxiliaryDeviceStateForRef(IOHIDDeviceRef device) {
    for (int i = 0; i < gAuxiliaryDeviceCount; i++) {
        if (gAuxiliaryDevices[i].isActive && gAuxiliaryDevices[i].device == device) {
            return &gAuxiliaryDevices[i];
        }
    }
    return NULL;
}

HIDAuxiliaryDeviceState* AllocateAuxiliaryDeviceState(IOHIDDeviceRef device, uint32_t locationID) {
    if (gAuxiliaryDeviceCount >= kMaxAuxiliaryDevices) {
        fprintf(stderr, "Maximum number of auxiliary HID devices (%d) reached.\n", kMaxAuxiliaryDevices);
        TUCHIDLog("maximum auxiliary HID devices reached (%d)", kMaxAuxiliaryDevices);
        return NULL;
    }

    HIDAuxiliaryDeviceState *state = &gAuxiliaryDevices[gAuxiliaryDeviceCount];
    memset(state, 0, sizeof(HIDAuxiliaryDeviceState));

    state->device = device;
    state->locationID = locationID;
    state->isActive = TRUE;

    gAuxiliaryDeviceCount++;
    return state;
}

void DeallocateAuxiliaryDeviceState(IOHIDDeviceRef device) {
    int index = -1;
    for (int i = 0; i < gAuxiliaryDeviceCount; i++) {
        if (gAuxiliaryDevices[i].isActive && gAuxiliaryDevices[i].device == device) {
            index = i;
            break;
        }
    }
    if (index < 0) return;

    HIDAuxiliaryDeviceState *state = &gAuxiliaryDevices[index];
    if (state->seized) {
        IOHIDDeviceClose(state->device, kIOHIDOptionsTypeSeizeDevice);
        TUCHIDLog("released auxiliary HID interface location=0x%08x", state->locationID);
        state->seized = false;
    }

    gAuxiliaryDeviceCount--;
    if (index < gAuxiliaryDeviceCount) {
        gAuxiliaryDevices[index] = gAuxiliaryDevices[gAuxiliaryDeviceCount];
    }
    memset(&gAuxiliaryDevices[gAuxiliaryDeviceCount], 0, sizeof(HIDAuxiliaryDeviceState));
}


HIDDeviceState* AllocateDeviceState(IOHIDDeviceRef device, uint32_t locationID) {
    if (gDeviceCount >= kMaxTouchscreens) {
        fprintf(stderr, "Maximum number of touchscreens (%d) reached.\n", kMaxTouchscreens);
        TUCHIDLog("maximum touchscreen devices reached (%d)", kMaxTouchscreens);
        return NULL;
    }

    HIDDeviceState *state = &gDevices[gDeviceCount];
    memset(state, 0, sizeof(HIDDeviceState));

    state->device = device;
    state->locationID = locationID;
    state->isActive = TRUE;
    state->contactCount = 1;
    state->touchCollectionElements = CFArrayCreateMutable(kCFAllocatorDefault, 0, NULL);
    state->contactIdentifiers = CFArrayCreateMutable(kCFAllocatorDefault, 0, NULL);
    state->storedInputValues = CFDictionaryCreateMutable(kCFAllocatorDefault, 0, NULL, NULL);
    
    gDeviceCount++;
    return state;
}


void DeallocateDeviceState(IOHIDDeviceRef device) {
    int index = -1;
    for (int i = 0; i < gDeviceCount; i++) {
        if (gDevices[i].isActive && gDevices[i].device == device) {
            index = i;
            break;
        }
    }
    if (index < 0) return;
    
    HIDDeviceState *state = &gDevices[index];

    if (state->seized) {
        IOHIDDeviceClose(state->device, kIOHIDOptionsTypeSeizeDevice);
        TUCHIDLog("released touchscreen interface location=0x%08x", state->locationID);
        state->seized = false;
    }

    if (state->queue) {
        IOHIDQueueStop(state->queue);
        CFRelease(state->queue);
    }
    if (state->touchCollectionElements) CFRelease(state->touchCollectionElements);
    if (state->contactIdentifiers) CFRelease(state->contactIdentifiers);
    if (state->storedInputValues) CFRelease(state->storedInputValues);
    
    // move last element into gap to keep array compact
    gDeviceCount--;
    if (index < gDeviceCount) {
        gDevices[index] = gDevices[gDeviceCount];
    }
    memset(&gDevices[gDeviceCount], 0, sizeof(HIDDeviceState));
}


#pragma mark General Debug Utilities




void PrintAddress(UInt8 *ptr, UInt64 length) {
    for (int i=0; i<length; i++) {
        printf("%02x ", ptr[i]);
        if ((i+1)%8 == 0) printf("  ");
        if ((i+1)%32 == 0) printf("\n");
    }
    printf("\n");
}


void PrintInput(IOHIDValueRef inHIDValue) {
    IOHIDElementRef elem = IOHIDValueGetElement(inHIDValue);
    CFIndex page = IOHIDElementGetUsagePage(elem);
    CFIndex usage = IOHIDElementGetUsage(elem);
    CFIndex value = IOHIDValueGetIntegerValue(inHIDValue);
    
    IOHIDElementCookie cookie = IOHIDElementGetCookie(elem);
    
    char pageDescr[6]  = "(---)";
    char usageDescr[10] = "(-------)";
    
    if (page == kHIDPage_GenericDesktop) {
        strcpy(pageDescr, "(GD) ");
        if (usage == kHIDUsage_GD_X) {
            strcpy(usageDescr, "(X)      ");
        } else if (usage == kHIDUsage_GD_Y) {
            strcpy(usageDescr, "(Y)      ");
        }
        
    } else if (page == kHIDPage_Digitizer) {
        strcpy(pageDescr, "(Dig)");
        
        if (usage == kHIDUsage_Dig_TipSwitch) {
            strcpy(usageDescr, "(Tip)    ");
        } else if (usage == kHIDUsage_Dig_ContactIdentifier) {
            strcpy(usageDescr, "(Cont ID)");
        } else if (usage == kHIDUsage_Dig_ContactCount) {
            strcpy(usageDescr, "(ContCnt)");
        } else if (usage == kHIDUsage_Dig_TouchValid) {
            strcpy(usageDescr, "(IsValid)");
        } else if (usage == kHIDUsage_Dig_RelativeScanTime) {
            strcpy(usageDescr, "(ScnTime)");
        } else if (usage == kHIDUsage_Dig_Width) {
            strcpy(usageDescr, "(Width)  ");
        } else if (usage == kHIDUsage_Dig_Height) {
            strcpy(usageDescr, "(Height) ");
        } else if (usage == kHIDUsage_Dig_Azimuth) {
            strcpy(usageDescr, "(Azimuth)");
        }
    }
    
    CFIndex  lMin = IOHIDElementGetLogicalMin(elem);
    CFIndex lMax = IOHIDElementGetLogicalMax(elem);
    
    printf("%u\t| %#02lx %s\t| %#02lx %s\t|%8ld\t(%ld-%ld)\n", cookie, page, pageDescr, usage, usageDescr, value, lMin, lMax);
}





#pragma mark - Storing Values


int64_t StorageKeyForElement(IOHIDElementRef element) {
    return IOHIDElementGetCookie(element);
}



CFIndex ValueOfElement(HIDDeviceState *device, IOHIDElementRef element) {
    
    if (!element) {
        return kCFNotFound;
    }
    
    int64_t hash = StorageKeyForElement(element);
    CFNumberRef key = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &hash);
    
    if (CFDictionaryContainsKey(device->storedInputValues, key)) {
        CFIndex value;
        CFNumberRef num = CFDictionaryGetValue(device->storedInputValues, key);
        CFNumberGetValue(num, kCFNumberCFIndexType, &value);
        CFRelease(key);
        return value;
        
    }
    CFRelease(key);
    return kCFNotFound;
    
}

static Boolean ElementIsUsage(IOHIDElementRef element, CFIndex page, CFIndex usage) {
    return IOHIDElementGetUsagePage(element) == page && IOHIDElementGetUsage(element) == usage;
}

static CGFloat NormalizedElementValue(IOHIDElementRef element, CFIndex value) {
    CGFloat min = (CGFloat)IOHIDElementGetLogicalMin(element);
    CGFloat max = (CGFloat)IOHIDElementGetLogicalMax(element);
    if (max == min) {
        return 0;
    }

    CGFloat curr = (CGFloat)value;
    CGFloat normalized = (curr - min) / (max - min);
    if (normalized < 0.0) return 0.0;
    if (normalized > 1.0) return 1.0;
    return normalized;
}

static Boolean CollectionContainsUsages(IOHIDElementRef collection,
                                        Boolean *hasX,
                                        Boolean *hasY,
                                        Boolean *hasTipSwitch) {
    CFArrayRef children = IOHIDElementGetChildren(collection);
    if (!children) return false;

    for (CFIndex i = 0; i < CFArrayGetCount(children); i++) {
        IOHIDElementRef child = (IOHIDElementRef)CFArrayGetValueAtIndex(children, i);

        if (ElementIsUsage(child, kHIDPage_GenericDesktop, kHIDUsage_GD_X)) {
            *hasX = true;
        } else if (ElementIsUsage(child, kHIDPage_GenericDesktop, kHIDUsage_GD_Y)) {
            *hasY = true;
        } else if (ElementIsUsage(child, kHIDPage_Digitizer, kHIDUsage_Dig_TipSwitch)) {
            *hasTipSwitch = true;
        }

        if (IOHIDElementGetType(child) == kIOHIDElementTypeCollection) {
            CollectionContainsUsages(child, hasX, hasY, hasTipSwitch);
        }
    }

    return *hasX && *hasY && *hasTipSwitch;
}

static Boolean IsTouchContactCollection(IOHIDElementRef element) {
    if (IOHIDElementGetType(element) != kIOHIDElementTypeCollection) return false;

    IOHIDElementCollectionType collectionType = IOHIDElementGetCollectionType(element);
    if (collectionType != kIOHIDElementCollectionTypeLogical &&
        collectionType != kIOHIDElementCollectionTypePhysical) {
        return false;
    }

    Boolean hasX = false;
    Boolean hasY = false;
    Boolean hasTipSwitch = false;
    return CollectionContainsUsages(element, &hasX, &hasY, &hasTipSwitch);
}

static void AppendTouchContactCollections(IOHIDElementRef root, CFMutableArrayRef collections, Boolean printTree, CFIndex depth) {
    CFArrayRef children = IOHIDElementGetChildren(root);
    if (!children) return;

    for (CFIndex i = 0; i < CFArrayGetCount(children); i++) {
        IOHIDElementRef child = (IOHIDElementRef)CFArrayGetValueAtIndex(children, i);
        if (IOHIDElementGetType(child) != kIOHIDElementTypeCollection) continue;

        CFIndex countBefore = CFArrayGetCount(collections);
        AppendTouchContactCollections(child, collections, printTree, depth + 1);

        if (CFArrayGetCount(collections) == countBefore && IsTouchContactCollection(child)) {
            CFArrayAppendValue(collections, child);

            if (printTree) {
                printf(" > Touch contact collection depth %ld index %ld\n", depth, i);
                CFArrayRef grandchildren = IOHIDElementGetChildren(child);
                for (CFIndex j = 0; j < CFArrayGetCount(grandchildren); j++) {
                    IOHIDElementRef gch = (IOHIDElementRef)CFArrayGetValueAtIndex(grandchildren, j);
                    printf("    > %#02x %#02x  [%ld]\n",
                           (unsigned int)IOHIDElementGetUsagePage(gch),
                           (unsigned int)IOHIDElementGetUsage(gch),
                           (long)IOHIDElementGetCookie(gch));
                }
            }
        }
    }
}

static Boolean DeviceIsAppleTouchPad(IOHIDDeviceRef dev) {
    int vendorID = DevicePropertyInt(dev, CFSTR(kIOHIDVendorIDKey));
    int usage = DeviceUsage(dev);
    return vendorID == 0x05ac && usage == kHIDUsage_Dig_TouchPad;
}



void StoreInputValue(HIDDeviceState *device, IOHIDValueRef hidValue) {
    
    CFIndex value = IOHIDValueGetIntegerValue(hidValue);
    IOHIDElementRef elem = IOHIDValueGetElement(hidValue);
    
    CFIndex keyValue = StorageKeyForElement(elem);
    
    CFNumberRef key = CFNumberCreate(kCFAllocatorDefault, kCFNumberSInt32Type, &keyValue);
    
    CFNumberRef num = CFNumberCreate(kCFAllocatorDefault, kCFNumberCFIndexType, &value);
    
    CFDictionarySetValue(device->storedInputValues, key, num);
    
    CFRelease(num);
    CFRelease(key);
    
    
    // special case: contact count could be zero in hybrid mode
    CFIndex page = IOHIDElementGetUsagePage(elem);
    CFIndex usage = IOHIDElementGetUsage(elem);
    
    if (page == kHIDPage_Digitizer && usage == kHIDUsage_Dig_ContactCount) {
        // hybrid mode can only exist if the old value is larger than the number of collections that can be communicated at once
        CFIndex numCollections = CFArrayGetCount(device->touchCollectionElements);
        
        if (device->contactCount > numCollections && value == 0 && device->hybridOffset > 0) {
            device->touchscreenUsesHybridMode = TRUE;
            
        } else {
            device->contactCount = value;
            device->hybridOffset = 0;
        }
    }
}




/**
 We need to inspect the HID tree as a whole once to see which elements are grouped into logical groups of touch data.
 Just pass in any element of the tree, the function will walk up the tree, search for the logical groups and rememeber them in the global variables.
 */
void IdentifyElements(HIDDeviceState *device, IOHIDElementRef anyElement, Boolean printTree) {
    
    IOHIDElementRef applicationCollection = anyElement;
    IOHIDElementType type = kIOHIDElementTypeOutput;
    
    while (type != kIOHIDElementTypeCollection) {
        IOHIDElementRef next = IOHIDElementGetParent(applicationCollection);
        if (next) {
            applicationCollection = next;
            type = IOHIDElementGetType(applicationCollection);
        } else {
            break;
        }
    }
    device->applicationCollectionElement = applicationCollection;
    
    
    CFArrayRef children = IOHIDElementGetChildren(applicationCollection);
    CFIndex numChildren = CFArrayGetCount(children);
    
    if (printTree) {
        printf("# parent (type %u) has %ld children:\n", type, numChildren);
    }
    
    
    AppendTouchContactCollections(applicationCollection, device->touchCollectionElements, printTree, 0);

    for (CFIndex i=0; i<numChildren; i++) {
        IOHIDElementRef element = (IOHIDElementRef)CFArrayGetValueAtIndex(children, i);
        
        CFIndex page = IOHIDElementGetUsagePage(element);
        CFIndex usage = IOHIDElementGetUsage(element);
        if (page == kHIDPage_Digitizer && usage == kHIDUsage_Dig_ContactCount) {
            if (printTree) {
                printf(" > Contact Count\n");
            }
        }
        
        else if (page == kHIDPage_Digitizer && usage == kHIDUsage_Dig_RelativeScanTime) {
            device->scanTimeElement = element;
            if (printTree) {
                printf(" > Scan Time\n");
            }
        }
        
        else {
            if (printTree) {
                printf(" > %#02lx %#02lx\n", page, usage);
            }
        }
    }
}









#pragma mark - Propagate Touch Data to next layer


void PrintTouchCollection(HIDDeviceState *device, IOHIDElementRef collection) {
    CFArrayRef children = IOHIDElementGetChildren(collection);
    
    // get stored values of all touches
    for (CFIndex i=0; i<CFArrayGetCount(children); i++) {
        IOHIDElementRef element = (IOHIDElementRef)CFArrayGetValueAtIndex(children, i);
        
        CFIndex page = IOHIDElementGetUsagePage(element);
        CFIndex usage = IOHIDElementGetUsage(element);
        CFIndex cookie = IOHIDElementGetCookie(element);
        CFIndex value = ValueOfElement(device, element);
        
        char pageDescr[6]  = "(---)";
        char usageDescr[10] = "(-------)";
        
        if (page == kHIDPage_GenericDesktop) {
            strcpy(pageDescr, "(GD) ");
            if (usage == kHIDUsage_GD_X) {
                strcpy(usageDescr, "(X)      ");
            } else if (usage == kHIDUsage_GD_Y) {
                strcpy(usageDescr, "(Y)      ");
            }
            
        } else if (page == kHIDPage_Digitizer) {
            strcpy(pageDescr, "(Dig)");
            
            if (usage == kHIDUsage_Dig_TipSwitch) {
                strcpy(usageDescr, "(Tip)    ");
            } else if (usage == kHIDUsage_Dig_ContactIdentifier) {
                strcpy(usageDescr, "(Cont ID)");
            } else if (usage == kHIDUsage_Dig_ContactCount) {
                strcpy(usageDescr, "(ContCnt)");
            } else if (usage == kHIDUsage_Dig_TouchValid) {
                strcpy(usageDescr, "(IsValid)");
            } else if (usage == kHIDUsage_Dig_RelativeScanTime) {
                strcpy(usageDescr, "(ScnTime)");
            } else if (usage == kHIDUsage_Dig_Width) {
                strcpy(usageDescr, "(Width)  ");
            } else if (usage == kHIDUsage_Dig_Height) {
                strcpy(usageDescr, "(Height) ");
            } else if (usage == kHIDUsage_Dig_Azimuth) {
                strcpy(usageDescr, "(Azimuth)");
            }
        }
        
        
        
        printf("[%ld]\t%#02lx\t%#02lx %s\t %8ld\n", (long)cookie, page, usage, usageDescr,  value);
    }
    printf("\n");
}


/**
 Dispatches touch data for the given collection, but only if all values needed were received
 */

static void ReadTouchDataFromElement(HIDDeviceState *device,
                                     IOHIDElementRef element,
                                     CGFloat *x,
                                     CGFloat *y,
                                     CFIndex *contactID,
                                     CFIndex *tipSwitch,
                                     CFIndex *isValid,
                                     CFIndex *width,
                                     CFIndex *height,
                                     CFIndex *azimuth) {
    CFIndex page = IOHIDElementGetUsagePage(element);
    CFIndex usage = IOHIDElementGetUsage(element);
    CFIndex value = ValueOfElement(device, element);

    if (value != kCFNotFound) {
        if (page == kHIDPage_GenericDesktop) {
            if (usage == kHIDUsage_GD_X) {
                *x = NormalizedElementValue(element, value);
            } else if (usage == kHIDUsage_GD_Y) {
                *y = NormalizedElementValue(element, value);
            }
        } else if (page == kHIDPage_Digitizer) {
            if (usage == kHIDUsage_Dig_ContactIdentifier) {
                *contactID = value;
            } else if (usage == kHIDUsage_Dig_TipSwitch) {
                *tipSwitch = value;
            } else if (usage == kHIDUsage_Dig_TouchValid) {
                *isValid = value;
            } else if (usage == kHIDUsage_Dig_Width) {
                *width = value;
            } else if (usage == kHIDUsage_Dig_Height) {
                *height = value;
            } else if (usage == kHIDUsage_Dig_Azimuth) {
                *azimuth = value;
            }
        }
    }

    if (IOHIDElementGetType(element) != kIOHIDElementTypeCollection) return;

    CFArrayRef children = IOHIDElementGetChildren(element);
    if (!children) return;

    for (CFIndex i = 0; i < CFArrayGetCount(children); i++) {
        IOHIDElementRef child = (IOHIDElementRef)CFArrayGetValueAtIndex(children, i);
        ReadTouchDataFromElement(device, child, x, y, contactID, tipSwitch, isValid, width, height, azimuth);
    }
}

void DispatchTouchDataForCollection(HIDDeviceState *device, IOHIDElementRef collection, CFIndex fallbackContactID) {
    static int loggedTouchSamples = 0;
    
    CGFloat x = -1;
    CGFloat y = -1;
    
    CFIndex contactID = fallbackContactID;
    CFIndex tipSwitch = 0;
    CFIndex isValid = 0;
    
    CFIndex width   = kCFNotFound;
    CFIndex height  = kCFNotFound;
    CFIndex azimuth = kCFNotFound;
    
    ReadTouchDataFromElement(device, collection, &x, &y, &contactID, &tipSwitch, &isValid, &width, &height, &azimuth);

    if (x < 0 || y < 0) {
        return;
    }

    if (loggedTouchSamples < 80) {
        TUCHIDLog("touch sample location=0x%08x contact=%ld x=%.5f y=%.5f tip=%ld valid=%ld seized=%d",
                  device->locationID,
                  contactID,
                  x,
                  y,
                  tipSwitch,
                  isValid,
                  device->seized);
        loggedTouchSamples++;
    }

    TouchInputManagerUpdateTouchPosition(gTouchManager, device->locationID, contactID, x, y, (int)tipSwitch, (int)isValid);
    
    //    if (width != kCFNotFound && height != kCFNotFound && azimuth != kCFNotFound) {
    //        TouchInputManagerUpdateTouchSize(gTouchManager, contactID, (CGFloat)width, (CGFloat)height, (CGFloat)azimuth);
    //    }
    
}



void DispatchTouches(HIDDeviceState *device) {
    
    CFIndex numCollections = CFArrayGetCount(device->touchCollectionElements);
    CFIndex remainingUpdates = device->contactCount - device->hybridOffset;
    
    CFIndex numUpdates = numCollections;
    if (remainingUpdates < numCollections) {
        numUpdates = remainingUpdates;
    }
    
    CFIndex numElementsToPost = CFArrayGetCount(device->touchCollectionElements);
    if (numUpdates < numElementsToPost)
        numElementsToPost = numUpdates;
    
    // update the touch data
    for (CFIndex i=0; i<numElementsToPost; i++) {
        IOHIDElementRef collection = (IOHIDElementRef)CFArrayGetValueAtIndex(device->touchCollectionElements, i);
        DispatchTouchDataForCollection(device, collection, device->hybridOffset + i);
    }
    
    device->hybridOffset = device->hybridOffset + numUpdates;
    
    if (device->hybridOffset == device->contactCount) {
        device->hybridOffset = 0;
    }
    
    if (device->hybridOffset == 0) {
        TouchInputManagerDidProcessReport(gTouchManager, device->locationID);
    }
    
}



#pragma mark - Exclusive HID Usage (Seizing)

/*!
 Brings a device's exclusive-open state in line with gSeizeTouchDevices.
 Seizing routes the device's events to us alone (macOS stops receiving them); releasing returns it to shared use.
 Idempotent — only opens/closes when the state actually changes.
 */
static void ApplySeizeState(HIDDeviceState *state) {
    if (gSeizeTouchDevices && !state->seized) {
        IOReturn r = IOHIDDeviceOpen(state->device, kIOHIDOptionsTypeSeizeDevice);
        if (r == kIOReturnSuccess) {
            state->seized = true;
            TUCHIDLog("seized touchscreen interface location=0x%08x contacts=%ld",
                      state->locationID,
                      state->contactCollectionCount);
        } else {
            fprintf(stderr, "Failed to seize device 0x%08x (IOReturn 0x%08x)\n", state->locationID, r);
            TUCHIDLog("failed to seize touchscreen interface location=0x%08x result=0x%08x",
                      state->locationID,
                      r);
        }
    } else if (!gSeizeTouchDevices && state->seized) {
        IOHIDDeviceClose(state->device, kIOHIDOptionsTypeSeizeDevice);
        TUCHIDLog("released touchscreen interface location=0x%08x", state->locationID);
        state->seized = false;
    }
}

static void ApplyAuxiliarySeizeState(HIDAuxiliaryDeviceState *state) {
    if (gSeizeTouchDevices && !state->seized) {
        IOReturn r = IOHIDDeviceOpen(state->device, kIOHIDOptionsTypeSeizeDevice);
        if (r == kIOReturnSuccess) {
            state->seized = true;
            TUCHIDLog("seized auxiliary HID interface location=0x%08x", state->locationID);
        } else {
            fprintf(stderr, "Failed to seize auxiliary HID interface 0x%08x (IOReturn 0x%08x)\n", state->locationID, r);
            TUCHIDLog("failed to seize auxiliary HID interface location=0x%08x result=0x%08x",
                      state->locationID,
                      r);
        }
    } else if (!gSeizeTouchDevices && state->seized) {
        IOHIDDeviceClose(state->device, kIOHIDOptionsTypeSeizeDevice);
        TUCHIDLog("released auxiliary HID interface location=0x%08x", state->locationID);
        state->seized = false;
    }
}


/*!
 Opt-in exclusive access. When enabled, every accepted touch interface (current andfuture) is seized so macOS no longer receives its events.
 Applies immediately to all currently-connected touch devices; pen interfaces we never registered stay shared, so the pen keeps working through macOS.
 */
void SetTouchDevicesSeized(bool seize) {
    gSeizeTouchDevices = seize;
    TUCHIDLog("set exclusive touchscreen access=%d touchDevices=%d auxiliaryDevices=%d",
              seize,
              gDeviceCount,
              gAuxiliaryDeviceCount);
    for (int i = 0; i < gDeviceCount; i++) {
        if (gDevices[i].isActive) {
            ApplySeizeState(&gDevices[i]);
        }
    }
    for (int i = 0; i < gAuxiliaryDeviceCount; i++) {
        if (gAuxiliaryDevices[i].isActive) {
            ApplyAuxiliarySeizeState(&gAuxiliaryDevices[i]);
        }
    }
}



#pragma mark - Callbacks

/*!
 @param context void * pointer to your data, often a pointer to an object.
 @param result Completion result of desired operation.
 @param inSender Interface instance sending the completion routine.
 */

static void Handle_QueueValueAvailable(
    void * _Nullable        context,
    IOReturn                result,
    void * _Nullable        inSender
) {
    HIDDeviceState *device = DeviceStateForRef((IOHIDDeviceRef)context);
    if (!device) return;

    do {
        IOHIDValueRef valueRef = IOHIDQueueCopyNextValueWithTimeout((IOHIDQueueRef) inSender, 0.);
        if (!valueRef)  {
            // finished processing 1 report
            DispatchTouches(device);
            break;
        }
        // process the HID value reference
        StoreInputValue(device, valueRef);
        
        // Don't forget to release our HID value reference
        CFRelease(valueRef);
    } while (1) ;
}


static void Handle_InputValueCallback (
    void *          inContext,      // context from IOHIDManagerRegisterInputValueCallback
    IOReturn        inResult,       // completion result for the input value operation
    void *          inSender,       // the IOHIDManagerRef
    IOHIDValueRef   inIOHIDValueRef // the new element value
) {
    HIDDeviceState *device = DeviceStateForRef((IOHIDDeviceRef)inContext);
    if (!device) return;

    if(!device->areElementRefsSet) {
        IOHIDElementRef e = IOHIDValueGetElement(inIOHIDValueRef);
        IdentifyElements(device, e, TRUE);
        device->areElementRefsSet = TRUE;
    }
    
    //PrintInput(inIOHIDValueRef);
    IOHIDElementRef elem = IOHIDValueGetElement(inIOHIDValueRef);
    
    Boolean added = IOHIDQueueContainsElement(device->queue, elem);
    if(!added) {
        IOHIDQueueAddElement(device->queue, elem);
        StoreInputValue(device, inIOHIDValueRef);
    }
    
}








/**
 Counts the logical collections that contain a ContactIdentifier, i.e. the number of
 simultaneous touch contacts this HID interface can report. This is how we tell the real
 multitouch surface (several contacts) apart from a sibling interface that only exposes a
 single-pointer or pen path (one or zero contacts) under the same locationID.
 */
static CFIndex CountContactCollections(IOHIDDeviceRef dev) {
    CFArrayRef elements = IOHIDDeviceCopyMatchingElements(dev, NULL, kIOHIDOptionsTypeNone);
    if (!elements) return 0;

    CFMutableArrayRef collections = CFArrayCreateMutable(kCFAllocatorDefault, 0, NULL);
    CFIndex contactCollections = 0;
    CFIndex count = CFArrayGetCount(elements);
    for (CFIndex i = 0; i < count; i++) {
        IOHIDElementRef el = (IOHIDElementRef)CFArrayGetValueAtIndex(elements, i);
        if (IOHIDElementGetType(el) == kIOHIDElementTypeCollection &&
            IOHIDElementGetParent(el) == NULL) {
            AppendTouchContactCollections(el, collections, false, 0);
        }
    }
    contactCollections = CFArrayGetCount(collections);
    CFRelease(collections);
    CFRelease(elements);
    return contactCollections;
}



// Allocates device state and wires up the queue + input callbacks for an interface we've
// decided to treat as the active touchscreen. The callback context is the device ref so
// callbacks resolve to the right per-interface state even when locationIDs collide.
static HIDDeviceState* RegisterTouchDevice(IOHIDDeviceRef dev, uint32_t locationID, CFIndex contactCount) {
    HIDDeviceState *device = AllocateDeviceState(dev, locationID);
    if (!device) return NULL;
    device->contactCollectionCount = contactCount;
    TUCHIDLog("register touchscreen interface location=0x%08x contacts=%ld",
              locationID,
              contactCount);

    void *context = (void *)dev;

    IOHIDQueueRef queue = IOHIDQueueCreate(kCFAllocatorDefault, dev, 1000, kNilOptions);
    IOHIDQueueRegisterValueAvailableCallback(queue, Handle_QueueValueAvailable, context);
    IOHIDQueueStart(queue);
    device->queue = queue;
    IOHIDQueueScheduleWithRunLoop(queue, gRunLoopRef, kCFRunLoopCommonModes);

    IOHIDDeviceRegisterInputValueCallback(dev, Handle_InputValueCallback, context);

    ApplySeizeState(device);
    return device;
}

static void RegisterAuxiliaryPointerDevice(IOHIDDeviceRef dev, uint32_t locationID) {
    if (AuxiliaryDeviceStateForRef(dev)) return;

    HIDAuxiliaryDeviceState *device = AllocateAuxiliaryDeviceState(dev, locationID);
    if (!device) return;

    printf("Registering auxiliary pointer interface for 0x%08x (seize-only)\n", locationID);
    TUCHIDLog("register auxiliary pointer interface location=0x%08x", locationID);
    ApplyAuxiliarySeizeState(device);
}


// this will be called when the HID Manager matches a new (hot plugged) HID device
static void Handle_DeviceMatchingCallback(
    void *          inContext,       // context from IOHIDManagerRegisterDeviceMatchingCallback
    IOReturn        inResult,        // the result of the matching operation
    void *          inSender,        // the IOHIDManagerRef for the new device
    IOHIDDeviceRef  inIOHIDDeviceRef // the new HID device
) {
    printf("%s(context: %p, result: %d, sender: %p, device: %p).\n",
           __PRETTY_FUNCTION__, inContext, inResult, inSender, (void*) inIOHIDDeviceRef);

    // read the location ID for this device
    CFNumberRef locationRef = IOHIDDeviceGetProperty(inIOHIDDeviceRef, CFSTR(kIOHIDLocationIDKey));
    uint32_t locationID = 0;
    if (locationRef) {
        CFNumberGetValue(locationRef, kCFNumberSInt32Type, &locationID);
    }

    printf("Touchscreen connected with locationID: 0x%08x\n", locationID);

    // A combo digitizer exposes several interfaces under one locationID. Keep only the one
    // that actually carries multitouch: the interface with the most contact collections.
    CFIndex contactCount = CountContactCollections(inIOHIDDeviceRef);
    LogDeviceSummary(inIOHIDDeviceRef, locationID, contactCount);
    if (contactCount == 0 && DeviceIsILITEKTP(inIOHIDDeviceRef) && DeviceIsMouseInterface(inIOHIDDeviceRef)) {
        RegisterAuxiliaryPointerDevice(inIOHIDDeviceRef, locationID);
        return;
    }

    if (contactCount == 0 || DeviceIsAppleTouchPad(inIOHIDDeviceRef)) {
        printf("Ignoring non-touchscreen digitizer interface for 0x%08x (%ld contact collections)\n",
               locationID, contactCount);
        TUCHIDLog("ignore interface location=0x%08x contacts=%ld appleTouchPad=%d",
                  locationID,
                  contactCount,
                  DeviceIsAppleTouchPad(inIOHIDDeviceRef));
        return;
    }

    HIDDeviceState *existing = RegisteredDeviceForLocationID(locationID);

    if (existing == NULL) {
        if (RegisterTouchDevice(inIOHIDDeviceRef, locationID, contactCount)) {
            TouchInputManagerDidConnectTouchscreen(gTouchManager, locationID);
        }
    } else if (contactCount > existing->contactCollectionCount) {
        // A better interface for an already-connected screen arrived (connect order is not
        // deterministic). Swap to it without bothering the upper layer — the locationID,
        // which is all the upper layer keys on, stays connected throughout.
        printf("Switching primary interface for 0x%08x: %ld -> %ld contact collections\n",
               locationID, existing->contactCollectionCount, contactCount);
        TUCHIDLog("switch primary interface location=0x%08x contacts=%ld->%ld",
                  locationID,
                  existing->contactCollectionCount,
                  contactCount);
        IOHIDDeviceRef oldDev = existing->device;
        IOHIDDeviceRegisterInputValueCallback(oldDev, NULL, NULL);
        DeallocateDeviceState(oldDev);
        RegisterTouchDevice(inIOHIDDeviceRef, locationID, contactCount);
    } else {
        printf("Ignoring secondary interface for 0x%08x (%ld <= %ld contact collections)\n",
               locationID, contactCount, existing->contactCollectionCount);
        TUCHIDLog("ignore secondary interface location=0x%08x contacts=%ld existing=%ld",
                  locationID,
                  contactCount,
                  existing->contactCollectionCount);
    }
}   // Handle_DeviceMatchingCallback



// this will be called when a HID device is removed (unplugged)
static void Handle_RemovalCallback(
                                   void *         inContext,       // context from IOHIDManagerRegisterDeviceMatchingCallback
                                   IOReturn       inResult,        // the result of the removing operation
                                   void *         inSender,        // the IOHIDManagerRef for the device being removed
                                   IOHIDDeviceRef inIOHIDDeviceRef // the removed HID device
) {
    printf("%s(context: %p, result: %d, sender: %p, device: %p).\n",
           __PRETTY_FUNCTION__, inContext, inResult, inSender, (void*) inIOHIDDeviceRef);
    
    // Only the interface we actually registered as the touchscreen has state. Secondary
    // interfaces we ignored at match time have none, so their removal is a no-op and must
    // not tell the upper layer the screen went away while the primary is still present.
    HIDDeviceState *device = DeviceStateForRef(inIOHIDDeviceRef);
    if (!device) {
        if (AuxiliaryDeviceStateForRef(inIOHIDDeviceRef)) {
            TUCHIDLog("auxiliary HID interface removed");
            DeallocateAuxiliaryDeviceState(inIOHIDDeviceRef);
        }
        return;
    }

    uint32_t locationID = device->locationID;
    printf("Touchscreen disconnected with locationID: 0x%08x\n", locationID);
    TUCHIDLog("touchscreen disconnected location=0x%08x", locationID);

    DeallocateDeviceState(inIOHIDDeviceRef);

    TouchInputManagerDidDisconnectTouchscreen(gTouchManager, locationID);
}   // Handle_RemovalCallback



#pragma mark - Start / Stop


// function to create matching dictionary
static CFMutableDictionaryRef CreateDeviceMatchingDictionary(UInt32 inUsagePage, UInt32 inUsage) {
    // create a dictionary to add usage page/usages to
    CFMutableDictionaryRef result = CFDictionaryCreateMutable(
                                                              kCFAllocatorDefault, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (result) {
        if (inUsagePage) {
            // Add key for device type to refine the matching dictionary.
            CFNumberRef pageCFNumberRef = CFNumberCreate(
                                                         kCFAllocatorDefault, kCFNumberIntType, &inUsagePage);
            if (pageCFNumberRef) {
                CFDictionarySetValue(result,
                                     CFSTR(kIOHIDDeviceUsagePageKey), pageCFNumberRef);
                CFRelease(pageCFNumberRef);
                
                // note: the usage is only valid if the usage page is also defined
                if (inUsage) {
                    CFNumberRef usageCFNumberRef = CFNumberCreate(
                                                                  kCFAllocatorDefault, kCFNumberIntType, &inUsage);
                    if (usageCFNumberRef) {
                        CFDictionarySetValue(result,
                                             CFSTR(kIOHIDDeviceUsageKey), usageCFNumberRef);
                        CFRelease(usageCFNumberRef);
                    } else {
                        fprintf(stderr, "%s: CFNumberCreate(usage) failed.", __PRETTY_FUNCTION__);
                    }
                }
            } else {
                fprintf(stderr, "%s: CFNumberCreate(usage page) failed.", __PRETTY_FUNCTION__);
            }
        }
    } else {
        fprintf(stderr, "%s: CFDictionaryCreateMutable failed.", __PRETTY_FUNCTION__);
    }
    return result;
}   // CreateDeviceMatchingDictionary





void OpenHIDManager(void *delegate) {
    gTouchManager = delegate;
    TUCHIDLog("open HID manager exclusiveDefault=%d", gSeizeTouchDevices);
    
    
    gHidManager = IOHIDManagerCreate(kCFAllocatorDefault, kIOHIDOptionsTypeNone);
    
    if (CFGetTypeID(gHidManager) != IOHIDManagerGetTypeID()) {
        printf("OH CRAP THIS IS NOT AN HID MANAGER");
    }
    
    
    //    CFMutableDictionaryRef keyboard =
    //    CreateDeviceMatchingDictionary(kHIDPage_Digitizer, kHIDUsage_Dig_Pen);
    //    CFMutableDictionaryRef keypad =
    //    CreateDeviceMatchingDictionary(kHIDPage_Digitizer, kHIDUsage_Dig_Touch);
    
    CFMutableDictionaryRef matchesList[] = {
        CreateDeviceMatchingDictionary(kHIDPage_Digitizer, kHIDUsage_Dig_TouchScreen),
        CreateDeviceMatchingDictionary(kHIDPage_Digitizer, kHIDUsage_Dig_TouchPad),
        CreateDeviceMatchingDictionary(kHIDPage_GenericDesktop, kHIDUsage_GD_Mouse),
    };
    
    
    
    CFArrayRef matches = CFArrayCreate(kCFAllocatorDefault,
                                       (const void **)matchesList, 3, NULL);
    IOHIDManagerSetDeviceMatchingMultiple(gHidManager, matches);
    CFRelease(matches);
    
    IOHIDManagerRegisterDeviceMatchingCallback(gHidManager, Handle_DeviceMatchingCallback, NULL);
    IOHIDManagerRegisterDeviceRemovalCallback(gHidManager, Handle_RemovalCallback, NULL);
    
    //    IOHIDManagerRegisterInputReportWithTimeStampCallback(gHidManager, Handle_ReportCallback, NULL);
    
    
    gRunLoopRef = CFRunLoopGetMain();
    
    IOHIDManagerScheduleWithRunLoop(gHidManager, gRunLoopRef,
                                    kCFRunLoopCommonModes);
    
    IOReturn result = IOHIDManagerOpen(gHidManager, kIOHIDOptionsTypeNone);
    TUCHIDLog("IOHIDManagerOpen result=0x%08x", result);
}



void CloseHIDManager(void) {
    TUCHIDLog("close HID manager");
    // clean up all active device states (DeallocateDeviceState releases any seize)
    while (gDeviceCount > 0) {
        DeallocateDeviceState(gDevices[0].device);
    }
    while (gAuxiliaryDeviceCount > 0) {
        DeallocateAuxiliaryDeviceState(gAuxiliaryDevices[0].device);
    }

    IOHIDManagerUnscheduleFromRunLoop(gHidManager, gRunLoopRef, kCFRunLoopCommonModes);
    IOHIDManagerClose(gHidManager, kIOHIDOptionsTypeNone);
}
