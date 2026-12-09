// SPDX-License-Identifier: BSD-2-Clause-Patent
// WUJI (SM8850 / TB324ZC): IOBlockStorageDevice bridge for authenticated SHNGROOT UFS windows
// (window 0 = OS, window 1 = SystemOS) so com.apple.filesystems.apfs discovers real IOMedia
// nodes in IORegistry and mounts both sealed volumes natively.
#include <IOKit/IOLib.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <string.h>

extern "C" {
int wuji_ufs_ensure_probed(void);
int wuji_ufs_window_info(unsigned w, uint64_t *bytes_out, uint8_t sha384_out[48]);
int wuji_ufs_window_read(unsigned w, uint64_t byte_off, uint32_t byte_len, void *dst);
int wuji_ufs_block_init(void);
int wuji_ufs_block_create_devices(void);
int wuji_ufs_block_rootdev(dev_t *dev, char *bsd_name, size_t bsd_name_len);
int native_verified_block_root_authorized(dev_t device);
int native_verified_block_volume_device(const char *uuid, dev_t *out_device, char *out_path, size_t path_len);
int native_verified_block_manifest_sha384(dev_t device, const char *uuid, uint8_t digest[48]);
}

namespace {

constexpr const char *kWujiOsUuid    = "2F8E6EED-68D5-4261-B8A3-12571BAA2DD4";
constexpr const char *kWujiSysOsUuid = "F914C62A-AD00-47C6-8281-5746291C339A";
constexpr uint32_t    kStageBytes    = 128U * 1024U;

bool
uuidEqFold(const char *a, const char *b)
{
	if (!a || !b) {
		return false;
	}
	while (*a && *b) {
		char ca = *a;
		char cb = *b;
		if (ca >= 'a' && ca <= 'f') ca = static_cast<char>(ca - 'a' + 'A');
		if (cb >= 'a' && cb <= 'f') cb = static_cast<char>(cb - 'a' + 'A');
		if (ca != cb) {
			return false;
		}
		++a;
		++b;
	}
	return *a == *b;
}

bool
normalizeUuidUpper(const char *in, char out[37])
{
	if (!in || strlen(in) != 36U) {
		return false;
	}
	for (size_t i = 0; i < 36U; ++i) {
		char c = in[i];
		if (c >= 'a' && c <= 'f') {
			c = static_cast<char>(c - 'a' + 'A');
		}
		out[i] = c;
	}
	out[36] = '\0';
	return true;
}

} // namespace

class WujiUfsBlockDevice : public IOBlockStorageDevice {
	OSDeclareDefaultStructors(WujiUfsBlockDevice)

	unsigned windowIndex = 0;
	uint64_t capacity = 0;
	uint8_t  manifestSha384[48] = {};
	IOLock  *gate = nullptr;
	uint8_t *staging = nullptr;
	bool     online = false;

public:
	bool initWindow(unsigned w);
	bool authenticatesVolume(const char *uuid, uint8_t *digestOut) const;

	bool start(IOService *provider) override;
	void stop(IOService *provider) override;
	void free() override;

	IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
	IOReturn doFormatMedia(UInt64) override { return kIOReturnUnsupported; }
	UInt32   doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
	char    *getVendorString() override { return const_cast<char *>("Wuji"); }
	char    *getProductString() override {
		return const_cast<char *>(windowIndex == 0U ? "Verified UFS OS" : "Verified UFS SystemOS");
	}
	char    *getRevisionString() override { return const_cast<char *>("1.0"); }
	char    *getAdditionalDeviceInfoString() override { return const_cast<char *>("SM8850 pinned UFS read-only"); }
	IOReturn reportBlockSize(UInt64 *value) override { *value = 512ULL; return kIOReturnSuccess; }
	IOReturn reportEjectability(bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn reportMaxValidBlock(UInt64 *value) override { *value = capacity ? (capacity - 1ULL) : 0ULL; return kIOReturnSuccess; }
	IOReturn reportMediaState(bool *present, bool *changed) override {
		*present = online;
		if (changed) {
			*changed = false;
		}
		return kIOReturnSuccess;
	}
	IOReturn reportRemovability(bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn reportWriteProtection(bool *value) override { *value = true; return kIOReturnSuccess; }
	IOReturn doSynchronizeCache() override { return online ? kIOReturnSuccess : kIOReturnNotReady; }
	IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override { return doSynchronizeCache(); }
	IOReturn getWriteCacheState(bool *value) override { *value = false; return kIOReturnSuccess; }
	IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }
	IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
	                          IOStorageAttributes *attributes, IOStorageCompletion *completion) override;
};

OSDefineMetaClassAndStructors(WujiUfsBlockDevice, IOBlockStorageDevice)

bool
WujiUfsBlockDevice::initWindow(unsigned w)
{
	if (!IOBlockStorageDevice::init(nullptr)) {
		return false;
	}
	uint64_t bytes = 0;
	if (!wuji_ufs_window_info(w, &bytes, manifestSha384) || bytes == 0 || (bytes & 511ULL) != 0) {
		return false;
	}
	windowIndex = w;
	capacity = bytes / 512ULL;
	setName(w == 0U ? "WujiUfsOS" : "WujiUfsSystemOS");
	return true;
}

bool
WujiUfsBlockDevice::authenticatesVolume(const char *uuid, uint8_t *digestOut) const
{
	if (!online || !uuid) {
		return false;
	}
	const char *expected = (windowIndex == 0U) ? kWujiOsUuid :
	                       (windowIndex == 1U ? kWujiSysOsUuid : nullptr);
	if (!expected || !uuidEqFold(uuid, expected)) {
		return false;
	}
	if (digestOut) {
		memcpy(digestOut, manifestSha384, 48U);
	}
	return true;
}

bool
WujiUfsBlockDevice::start(IOService *provider)
{
	if (!IOBlockStorageDevice::start(provider)) {
		return false;
	}
	gate = IOLockAlloc();
	staging = static_cast<uint8_t *>(IOMallocZero(kStageBytes));
	if (!gate || !staging || capacity == 0) {
		return false;
	}
	OSDictionary *characteristics = OSDictionary::withCapacity(1);
	OSString *medium = OSString::withCString(kIOPropertyMediumTypeSolidStateKey);
	if (characteristics && medium && characteristics->setObject(kIOPropertyMediumTypeKey, medium)) {
		setProperty(kIOPropertyDeviceCharacteristicsKey, characteristics);
	}
	OSSafeReleaseNULL(medium);
	OSSafeReleaseNULL(characteristics);

	online = true;
	registerService();
	return true;
}

void
WujiUfsBlockDevice::stop(IOService *provider)
{
	online = false;
	IOBlockStorageDevice::stop(provider);
}

void
WujiUfsBlockDevice::free()
{
	if (staging) {
		IOFree(staging, kStageBytes);
		staging = nullptr;
	}
	if (gate) {
		IOLockFree(gate);
		gate = nullptr;
	}
	IOBlockStorageDevice::free();
}

IOReturn
WujiUfsBlockDevice::doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                                     IOStorageAttributes *, IOStorageCompletion *completion)
{
	if (!buffer || !completion || !completion->action || !count || block >= capacity ||
	    count > capacity - block || count > UINT64_MAX / 512ULL ||
	    buffer->getLength() < count * 512ULL) {
		return kIOReturnBadArgument;
	}
	if (buffer->getDirection() != kIODirectionIn) {
		return kIOReturnNotWritable;
	}
	if (!gate || !staging) {
		return kIOReturnNotReady;
	}
	const uint64_t totalBytes = count * 512ULL;
	uint64_t actual = 0;
	IOReturn result = kIOReturnSuccess;

	IOLockLock(gate);
	if (!online) {
		result = kIOReturnNotReady;
	} else {
		while (actual < totalBytes) {
			uint64_t rem = totalBytes - actual;
			uint32_t chunk = (rem > kStageBytes) ? kStageBytes : static_cast<uint32_t>(rem);
			int err = wuji_ufs_window_read(windowIndex, block * 512ULL + actual, chunk, staging);
			if (err != 0) {
				result = kIOReturnIOError;
				break;
			}
			if (buffer->writeBytes(actual, staging, chunk) != chunk) {
				result = kIOReturnIOError;
				break;
			}
			actual += chunk;
		}
	}
	IOLockUnlock(gate);

	completion->action(completion->target, completion->parameter, result, actual);
	return kIOReturnSuccess;
}

namespace {

WujiUfsBlockDevice *gDevices[2] = { nullptr, nullptr };

int
verifiedVolumeQuery(dev_t device, const char *expectedUuid, uint8_t *manifestDigest)
{
	if (device == NODEV) {
		return 0;
	}
	OSDictionary *matching = IOService::serviceMatching("IOMedia");
	OSDictionary *properties = OSDictionary::withCapacity(2);
	OSNumber *mjr = OSNumber::withNumber(static_cast<unsigned>(major(static_cast<uint32_t>(device))), 32);
	OSNumber *mnr = OSNumber::withNumber(static_cast<unsigned>(minor(static_cast<uint32_t>(device))), 32);
	if (!matching || !properties || !mjr || !mnr) {
		OSSafeReleaseNULL(mnr);
		OSSafeReleaseNULL(mjr);
		OSSafeReleaseNULL(properties);
		OSSafeReleaseNULL(matching);
		return 0;
	}
	bool ready = properties->setObject(kIOBSDMajorKey, mjr) &&
	             properties->setObject(kIOBSDMinorKey, mnr) &&
	             matching->setObject("IOPropertyMatch", properties);
	mjr->release();
	mnr->release();
	properties->release();
	OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
	matching->release();
	if (!iterator) {
		return 0;
	}
	unsigned matches = 0;
	bool authenticated = false;
	while (OSObject *object = iterator->getNextObject()) {
		IOService *media = OSDynamicCast(IOService, object);
		if (!media) {
			continue;
		}
		if (++matches != 1U) {
			authenticated = false;
			break;
		}
		OSString *uuid = OSDynamicCast(OSString, media->getProperty("UUID"));
		if (!uuid || uuid->getLength() != 36U) {
			continue;
		}
		if (expectedUuid && !uuidEqFold(uuid->getCStringNoCopy(), expectedUuid)) {
			continue;
		}
		unsigned depth = 0;
		for (IOService *provider = media; provider && depth < 64U; provider = provider->getProvider(), ++depth) {
			WujiUfsBlockDevice *block = OSDynamicCast(WujiUfsBlockDevice, provider);
			if (!block) {
				continue;
			}
			authenticated = block->authenticatesVolume(uuid->getCStringNoCopy(), manifestDigest);
			break;
		}
	}
	iterator->release();
	if (!authenticated || matches != 1U) {
		if (manifestDigest) {
			bzero(manifestDigest, 48U);
		}
		return 0;
	}
	return 1;
}

int
findVolumeByUuid(const char *uuid, unsigned maxAttempts, dev_t *outDevice, char *outBsdName, size_t bsdNameLen)
{
	char upper[37];
	if (!normalizeUuidUpper(uuid, upper) || !outDevice || !outBsdName || bsdNameLen < 6U) {
		return 0;
	}
	*outDevice = NODEV;
	outBsdName[0] = '\0';

	for (unsigned attempt = 0; attempt < maxAttempts; ++attempt) {
		OSDictionary *matching = IOService::serviceMatching("IOMedia");
		OSDictionary *properties = OSDictionary::withCapacity(1);
		OSString *wanted = OSString::withCString(upper);
		if (!matching || !properties || !wanted) {
			OSSafeReleaseNULL(wanted);
			OSSafeReleaseNULL(properties);
			OSSafeReleaseNULL(matching);
			return 0;
		}
		bool ready = properties->setObject("UUID", wanted) &&
		             matching->setObject("IOPropertyMatch", properties);
		wanted->release();
		properties->release();
		OSIterator *iterator = ready ? IOService::getMatchingServices(matching) : nullptr;
		matching->release();
		if (iterator) {
			unsigned matches = 0;
			bool authenticated = false;
			dev_t candidate = NODEV;
			char candidateName[64] = {};
			while (OSObject *object = iterator->getNextObject()) {
				IOService *media = OSDynamicCast(IOService, object);
				if (!media) {
					continue;
				}
				OSString *identity = OSDynamicCast(OSString, media->getProperty("UUID"));
				OSString *name = OSDynamicCast(OSString, media->getProperty(kIOBSDNameKey));
				OSNumber *mjr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey));
				OSNumber *mnr = OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey));
				if (!identity || !uuidEqFold(identity->getCStringNoCopy(), upper) ||
				    !name || !mjr || !mnr ||
				    !name->getLength() || name->getLength() >= sizeof(candidateName) ||
				    name->getLength() >= bsdNameLen ||
				    mjr->unsigned64BitValue() > 255ULL || mnr->unsigned64BitValue() > 0xffffffULL) {
					continue;
				}
				bool okProvider = false;
				unsigned depth = 0;
				for (IOService *provider = media; provider && depth < 64U; provider = provider->getProvider(), ++depth) {
					WujiUfsBlockDevice *block = OSDynamicCast(WujiUfsBlockDevice, provider);
					if (!block) {
						continue;
					}
					okProvider = block->authenticatesVolume(upper, nullptr);
					break;
				}
				if (!okProvider) {
					continue;
				}
				if (++matches != 1U) {
					authenticated = false;
					break;
				}
				candidate = static_cast<dev_t>(makedev(mjr->unsigned32BitValue(), mnr->unsigned32BitValue()));
				strlcpy(candidateName, name->getCStringNoCopy(), sizeof(candidateName));
				authenticated = true;
			}
			iterator->release();
			if (authenticated && matches == 1U) {
				*outDevice = candidate;
				strlcpy(outBsdName, candidateName, bsdNameLen);
				return 1;
			}
		}
		if (attempt + 1U < maxAttempts) {
			IOSleep(50);
		}
	}
	return 0;
}

} // namespace

extern "C" int
wuji_ufs_block_create_devices(void)
{
	IOService *platform = IOService::getPlatform();
	if (!platform) {
		IOLog("wuji: WujiUfsBlockDevice missing IOPlatformExpert\n");
		return ENXIO;
	}
	for (unsigned w = 0; w < 2U; ++w) {
		if (gDevices[w]) {
			continue;
		}
		WujiUfsBlockDevice *dev = new WujiUfsBlockDevice;
		if (!dev) {
			return ENOMEM;
		}
		bool inited = dev->initWindow(w);
		bool attached = inited && dev->attach(platform);
		bool started = attached && dev->start(platform);
		IOLog("wuji: WujiUfsBlockDevice[%u] init=%d attach=%d start=%d\n",
		      w, inited ? 1 : 0, attached ? 1 : 0, started ? 1 : 0);
		if (!started) {
			if (attached) {
				dev->detach(platform);
			}
			dev->release();
			return ENXIO;
		}
		gDevices[w] = dev;
	}
	return 0;
}

extern "C" int
wuji_ufs_block_rootdev(dev_t *dev, char *bsd_name, size_t bsd_name_len)
{
	if (!dev || !bsd_name || bsd_name_len < 6U) {
		return EINVAL;
	}
	int err = wuji_ufs_ensure_probed();
	if (err != 0) {
		return err;
	}
	err = wuji_ufs_block_init();
	if (err != 0) {
		return err;
	}
	if (!findVolumeByUuid(kWujiOsUuid, 600U, dev, bsd_name, bsd_name_len)) {
		IOLog("wuji: timed out waiting for OS IOMedia UUID %s\n", kWujiOsUuid);
		return ENXIO;
	}
	IOLog("wuji: root IOMedia ready: /dev/%s (major %d, minor %d)\n",
	      bsd_name, major(static_cast<uint32_t>(*dev)), minor(static_cast<uint32_t>(*dev)));
	return 0;
}

extern "C" int
native_verified_block_root_authorized(dev_t device)
{
	return verifiedVolumeQuery(device, nullptr, nullptr);
}

extern "C" int
native_verified_block_volume_device(const char *uuid, dev_t *out_device, char *out_path, size_t path_len)
{
	if (!uuid || !out_device || !out_path || path_len < 12U) {
		return 0;
	}
	char bsdName[64] = {};
	if (!findVolumeByUuid(uuid, 300U, out_device, bsdName, sizeof(bsdName))) {
		return 0;
	}
	snprintf(out_path, path_len, "/dev/%s", bsdName);
	return 1;
}

extern "C" int
native_verified_block_manifest_sha384(dev_t device, const char *uuid, uint8_t digest[48])
{
	if (!digest) {
		return 0;
	}
	bzero(digest, 48U);
	if (!uuid || strlen(uuid) != 36U) {
		return 0;
	}
	return verifiedVolumeQuery(device, uuid, digest);
}
