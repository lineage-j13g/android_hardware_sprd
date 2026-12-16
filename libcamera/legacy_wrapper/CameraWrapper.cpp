/*
 * Legacy Spreadtrum camera HAL1 wrapper
 *
 * Android 9-facing module:
 *     camera.sc8830.so
 *
 * Wrapped stock Spreadtrum module:
 *     camera.vendor.sc8830.so
 *
 * Bridges the legacy HAL1 ABI to the Android camera framework and applies
 * the compatibility shims required by the stock vendor implementation.
 */

#define LOG_TAG "SPRD_CAMWRAP"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef SPRD_CAMERA_TORCH_PATH
#endif

#include <hardware/camera.h>
#include <hardware/hardware.h>
#include <log/log.h>
#include <utils/Timers.h>

static pthread_mutex_t gVendorModuleLock = PTHREAD_MUTEX_INITIALIZER;
static camera_module_t *gVendorModule = NULL;

#ifdef SPRD_CAMERA_TORCH_PATH
// On j13g the rear camera is ID 0, and the front has no flash.
static constexpr char kTorchCameraId[] = "0";
static pthread_mutex_t gTorchLock = PTHREAD_MUTEX_INITIALIZER;

namespace {
struct TorchLockGuard {
    TorchLockGuard() { pthread_mutex_lock(&gTorchLock); }
    ~TorchLockGuard() { pthread_mutex_unlock(&gTorchLock); }
};
}
static const camera_module_callbacks_t *gModuleCallbacks = nullptr;
static unsigned int gOpenCameras = 0;
static bool gTorchOn = false;

static int write_torch(bool enabled)
{
    int fd = TEMP_FAILURE_RETRY(open(SPRD_CAMERA_TORCH_PATH, O_WRONLY | O_CLOEXEC));
    if (fd < 0) {
        ALOGE("Cannot open rear torch: %s", strerror(errno));
        return -ENODEV;
    }

    ssize_t written = TEMP_FAILURE_RETRY(write(fd, enabled ? "1" : "0", 1));
    int error = errno;
    close(fd);
    if (written != 1) {
        ALOGE("Cannot set rear torch: %s", written < 0 ? strerror(error) : "short write");
        return -ENODEV;
    }
    gTorchOn = enabled;
    return 0;
}

// Call with gTorchLock held to keep notifications in the same order as writes.
static void report_torch_status(int status)
{
    if (gModuleCallbacks && gModuleCallbacks->torch_mode_status_change)
        gModuleCallbacks->torch_mode_status_change(gModuleCallbacks, kTorchCameraId, status);
}

static int camera_module_init()
{
    // A previous camera provider may have died while the LED was on.
    // The camera is still usable if the torch node is unavailable.
    write_torch(false);
    return 0;
}

static int camera_set_module_callbacks(const camera_module_callbacks_t *callbacks)
{
    TorchLockGuard lock;
    gModuleCallbacks = callbacks;
    return 0;
}

static int camera_set_torch_mode(const char *id, bool enabled)
{
    if (!id)
        return -EINVAL;
    if (strcmp(id, kTorchCameraId) != 0)
        return strcmp(id, "1") == 0 ? -ENOSYS : -EINVAL;

    TorchLockGuard lock;
    if (gOpenCameras != 0)
        return -EBUSY;

    int ret = write_torch(enabled);
    if (ret == 0) {
        report_torch_status(enabled ? TORCH_MODE_STATUS_AVAILABLE_ON
                                    : TORCH_MODE_STATUS_AVAILABLE_OFF);
    }
    return ret;
}

static int reserve_camera()
{
    TorchLockGuard lock;
    if (gTorchOn) {
        int ret = write_torch(false);
        if (ret != 0)
            return ret;
    }
    if (gOpenCameras++ == 0)
        report_torch_status(TORCH_MODE_STATUS_NOT_AVAILABLE);
    return 0;
}

static void release_camera()
{
    TorchLockGuard lock;
    if (--gOpenCameras == 0)
        report_torch_status(TORCH_MODE_STATUS_AVAILABLE_OFF);
}
#endif

#define SPRD_MAX_MEMORY_BRIDGES 64

typedef struct sprd_memory_bridge {
    int used;
    int fd;
    const void *owner;

    camera_memory_t *memory;
    camera_release_memory orig_release;

    void *framework_base;
    void *vendor_base;

    size_t size;
} sprd_memory_bridge_t;

/*
 * Only large (frame) heaps need the framework -> vendor address bridge.
 * Small heaps such as the 28-byte video metadata heap are addressed by the
 * stock HAL through camera_memory_t::data itself, so translating them makes
 * the HAL compute a bogus buffer index and crash in releaseRecordingFrame.
 */
#define SPRD_MIN_BRIDGED_BUF_SIZE 4096

/*
 * Global so that the release hook (which has no user pointer) can find its
 * entry, and so entries outlive the wrapper device if the HAL frees late.
 */
static sprd_memory_bridge_t gMemoryBridges[SPRD_MAX_MEMORY_BRIDGES];

typedef struct wrapper_camera_device {
    camera_device_t base;
    camera_device_t *vendor;

    int id;
    int released;
    volatile int closed;

    camera_notify_callback notify_cb;
    camera_data_callback data_cb;
    camera_data_timestamp_callback data_cb_timestamp;
    camera_request_memory get_memory;
    void *framework_user;

    unsigned int memory_bridge_warn_count;
    unsigned int release_bridge_warn_count;
    unsigned int null_cookie_count;
} wrapper_camera_device_t;

static pthread_mutex_t gCallbackContextLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t gMemoryBridgeLock = PTHREAD_MUTEX_INITIALIZER;
static wrapper_camera_device_t *gActiveCallbackContext = NULL;

static inline wrapper_camera_device_t *wrapper_from_device(camera_device_t *device)
{
    return reinterpret_cast<wrapper_camera_device_t *>(device);
}

static inline bool wrapper_is_closed(const wrapper_camera_device_t *w)
{
    return w != NULL &&
           __atomic_load_n(&w->closed, __ATOMIC_ACQUIRE) != 0;
}

static void set_active_callback_context(wrapper_camera_device_t *w)
{
    pthread_mutex_lock(&gCallbackContextLock);
    gActiveCallbackContext = w;
    pthread_mutex_unlock(&gCallbackContextLock);
}

static void clear_active_callback_context(wrapper_camera_device_t *w)
{
    pthread_mutex_lock(&gCallbackContextLock);
    if (gActiveCallbackContext == w)
        gActiveCallbackContext = NULL;
    pthread_mutex_unlock(&gCallbackContextLock);
}

static wrapper_camera_device_t *resolve_callback_context(
        void *user, const char *callback_name)
{
    if (user != NULL)
        return reinterpret_cast<wrapper_camera_device_t *>(user);

    pthread_mutex_lock(&gCallbackContextLock);
    wrapper_camera_device_t *w = gActiveCallbackContext;
    pthread_mutex_unlock(&gCallbackContextLock);

    if (w == NULL) {
        ALOGE("%s: vendor passed NULL callback cookie and no active context",
              callback_name);
        return NULL;
    }

    if (__atomic_fetch_add(&w->null_cookie_count, 1U, __ATOMIC_RELAXED) < 4U) {
        ALOGW("%s: vendor passed NULL callback cookie, using active id=%d",
              callback_name, w->id);
    }

    return w;
}

typedef void *(*sprd_get_base_for_fd_fn)(int fd);

static pthread_once_t gSprdMemoryHelperOnce =
        PTHREAD_ONCE_INIT;

static void *gSprdMemoryCompatHandle = NULL;
static sprd_get_base_for_fd_fn gSprdGetBaseForFd = NULL;

static void sprd_resolve_memory_helper()
{
    /*
     * libmemoryheapion_sprd_legacy is already loaded as a private dependency
     * of camera.vendor.sc8830.so.
     *
     * RTLD_DEFAULT cannot see its unique compatibility helper because
     * the stock HAL dependency lives in a local linker scope.
     *
     * Obtain an explicit local handle instead. RTLD_LOCAL is important:
     * do not promote the legacy MemoryHeapIon C++ symbols into global
     * lookup scope.
     */
    gSprdMemoryCompatHandle =
        dlopen("libmemoryheapion_sprd_legacy.so",
               RTLD_NOW | RTLD_LOCAL);

    if (gSprdMemoryCompatHandle == NULL) {
        ALOGW("memory bridge: dlopen by soname failed: %s",
              dlerror());

        /*
         * Fallback for old non-Treble vendor layouts.
         */
        gSprdMemoryCompatHandle =
            dlopen("/system/vendor/lib/libmemoryheapion_sprd_legacy.so",
                   RTLD_NOW | RTLD_LOCAL);
    }

    if (gSprdMemoryCompatHandle == NULL) {
        ALOGE("memory bridge: compat dlopen failed: %s",
              dlerror());
        return;
    }

    dlerror();

    void *symbol =
        dlsym(gSprdMemoryCompatHandle,
              "sprd_legacy_memoryheapion_get_base_for_fd");

    const char *error = dlerror();

    if (error != NULL || symbol == NULL) {
        ALOGE("memory bridge: helper dlsym failed: %s",
              error != NULL ? error : "symbol is NULL");
        return;
    }

    gSprdGetBaseForFd =
        reinterpret_cast<sprd_get_base_for_fd_fn>(symbol);

}

static void *sprd_get_legacy_base_for_fd(int fd)
{
    pthread_once(
            &gSprdMemoryHelperOnce,
            sprd_resolve_memory_helper);

    if (gSprdGetBaseForFd == NULL)
        return NULL;

    return gSprdGetBaseForFd(fd);
}

/*
 * Installed as camera_memory_t::release for bridged heaps: forget the bridge
 * before the framework unmaps the heap, so a later heap mapped at the same
 * address is never translated with stale data.
 */
static void bridged_memory_release(camera_memory_t *memory)
{
    camera_release_memory orig = NULL;

    pthread_mutex_lock(&gMemoryBridgeLock);

    for (int i = 0; i < SPRD_MAX_MEMORY_BRIDGES; ++i) {
        sprd_memory_bridge_t *entry = &gMemoryBridges[i];

        if (entry->used && entry->memory == memory) {
            orig = entry->orig_release;
            memset(entry, 0, sizeof(*entry));
            break;
        }
    }

    pthread_mutex_unlock(&gMemoryBridgeLock);

    if (orig == NULL) {
        ALOGE("bridged release: no original release for %p, leaking",
              memory);
        return;
    }

    memory->release = orig;
    orig(memory);
}

static void remember_memory_bridge(
        wrapper_camera_device_t *w,
        int fd,
        camera_memory_t *memory,
        size_t buf_size,
        unsigned int num_bufs)
{
    if (w == NULL ||
        fd < 0 ||
        memory == NULL ||
        memory->data == NULL ||
        memory->release == NULL ||
        num_bufs == 0) {
        return;
    }

    if (buf_size < SPRD_MIN_BRIDGED_BUF_SIZE)
        return;

    if (buf_size > ((size_t)-1) / num_bufs)
        return;

    size_t total_size = buf_size * num_bufs;

    void *vendor_base =
        sprd_get_legacy_base_for_fd(fd);

    if (vendor_base == NULL) {
        if (w->memory_bridge_warn_count++ < 4) {
            ALOGW("memory bridge id=%d fd=%d: "
                  "legacy vendor base not found, framework=%p",
                  w->id, fd, memory->data);
        }
        return;
    }

    if (vendor_base == memory->data)
        return;

    pthread_mutex_lock(&gMemoryBridgeLock);

    int slot = -1;

    for (int i = 0; i < SPRD_MAX_MEMORY_BRIDGES; ++i) {
        if (!gMemoryBridges[i].used) {
            slot = i;
            break;
        }
    }

    if (slot >= 0) {
        sprd_memory_bridge_t *entry = &gMemoryBridges[slot];

        entry->used = 1;
        entry->fd = fd;
        entry->owner = w;
        entry->memory = memory;
        entry->orig_release = memory->release;
        entry->framework_base = memory->data;
        entry->vendor_base = vendor_base;
        entry->size = total_size;

        memory->release = bridged_memory_release;
    } else {
        ALOGE("memory bridge id=%d: table full", w->id);
    }

    pthread_mutex_unlock(&gMemoryBridgeLock);
}

static const void *translate_recording_opaque(
        wrapper_camera_device_t *w,
        const void *opaque)
{
    if (w == NULL || opaque == NULL)
        return opaque;

    uintptr_t address =
        reinterpret_cast<uintptr_t>(opaque);

    const void *translated = opaque;
    bool found = false;

    pthread_mutex_lock(&gMemoryBridgeLock);

    for (int i = 0; i < SPRD_MAX_MEMORY_BRIDGES; ++i) {
        sprd_memory_bridge_t *entry = &gMemoryBridges[i];

        if (!entry->used ||
            entry->owner != w ||
            entry->framework_base == NULL ||
            entry->vendor_base == NULL ||
            entry->size == 0) {
            continue;
        }

        uintptr_t framework_start =
            reinterpret_cast<uintptr_t>(
                    entry->framework_base);

        uintptr_t framework_end =
            framework_start + entry->size;

        if (framework_end < framework_start)
            continue;

        if (address >= framework_start &&
            address < framework_end) {

            size_t offset =
                address - framework_start;

            translated =
                reinterpret_cast<const void *>(
                    reinterpret_cast<uintptr_t>(
                            entry->vendor_base)
                    + offset);
            found = true;

            break;
        }
    }

    pthread_mutex_unlock(&gMemoryBridgeLock);

    if (!found && w->release_bridge_warn_count++ < 4) {
        ALOGW("release bridge id=%d: no mapping for opaque=%p",
              w->id, opaque);
    }

    return translated;
}

static int check_vendor_module()
{
    if (gVendorModule != NULL)
        return 0;

    pthread_mutex_lock(&gVendorModuleLock);

    if (gVendorModule == NULL) {
        const hw_module_t *module = NULL;

        int ret = hw_get_module_by_class(
                CAMERA_HARDWARE_MODULE_ID, "vendor", &module);

        if (ret != 0 || module == NULL) {
            ALOGE("failed to load stock camera vendor HAL: ret=%d module=%p",
                  ret, module);
            pthread_mutex_unlock(&gVendorModuleLock);
            return ret != 0 ? ret : -ENODEV;
        }

        gVendorModule = reinterpret_cast<camera_module_t *>(
                const_cast<hw_module_t *>(module));
        ALOGI("stock camera HAL loaded");
    }

    pthread_mutex_unlock(&gVendorModuleLock);
    return 0;
}

static bool valid_device(camera_device_t *device, const char *func)
{
    if (device == NULL) {
        ALOGE("%s: wrapper device is NULL", func);
        return false;
    }

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor == NULL || w->vendor->ops == NULL) {
        ALOGE("%s: vendor device/ops is NULL, id=%d", func, w->id);
        return false;
    }

    return true;
}

/********************************************************************
 * Callback bridge
 ********************************************************************/

static void wrapper_notify_cb(
        int32_t msg_type, int32_t ext1, int32_t ext2, void *user)
{
    wrapper_camera_device_t *w =
            resolve_callback_context(user, "notify");

    if (w == NULL || wrapper_is_closed(w) || w->notify_cb == NULL)
        return;

    w->notify_cb(msg_type, ext1, ext2, w->framework_user);
}

static void wrapper_data_cb(
        int32_t msg_type,
        const camera_memory_t *data,
        unsigned int index,
        camera_frame_metadata_t *metadata,
        void *user)
{
    wrapper_camera_device_t *w =
            resolve_callback_context(user, "data");

    if (w == NULL || wrapper_is_closed(w) || w->data_cb == NULL)
        return;

    w->data_cb(msg_type, data, index, metadata, w->framework_user);
}

static void wrapper_data_cb_timestamp(
        nsecs_t timestamp,
        int32_t msg_type,
        const camera_memory_t *data,
        unsigned int index,
        void *user)
{
    wrapper_camera_device_t *w =
            resolve_callback_context(user, "timestamp");

    if (w == NULL || wrapper_is_closed(w) ||
        w->data_cb_timestamp == NULL)
        return;

    w->data_cb_timestamp(
            timestamp, msg_type, data, index, w->framework_user);
}

static camera_memory_t *wrapper_get_memory(
        int fd, size_t buf_size, unsigned int num_bufs, void *user)
{
    wrapper_camera_device_t *w =
            resolve_callback_context(user, "get_memory");

    if (w == NULL)
        return NULL;

    if (wrapper_is_closed(w)) {
        return NULL;
    }

    if (w->get_memory == NULL) {
        ALOGE("get_memory id=%d: framework callback missing", w->id);
        return NULL;
    }

    camera_memory_t *memory =
        w->get_memory(
                fd,
                buf_size,
                num_bufs,
                w->framework_user);

    remember_memory_bridge(
            w,
            fd,
            memory,
            buf_size,
            num_bufs);

    return memory;
}

/********************************************************************
 * camera_device_ops_t bridge
 ********************************************************************/

static int camera_set_preview_window(
        camera_device_t *device, preview_stream_ops_t *window)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->set_preview_window == NULL)
        return -ENOSYS;

    int ret = w->vendor->ops->set_preview_window(w->vendor, window);
    return ret;
}

static void camera_set_callbacks(
        camera_device_t *device,
        camera_notify_callback notify_cb,
        camera_data_callback data_cb,
        camera_data_timestamp_callback data_cb_timestamp,
        camera_request_memory get_memory,
        void *user)
{
    if (!valid_device(device, __func__))
        return;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    w->notify_cb = notify_cb;
    w->data_cb = data_cb;
    w->data_cb_timestamp = data_cb_timestamp;
    w->get_memory = get_memory;
    w->framework_user = user;

    w->null_cookie_count = 0;

    /*
     * The stock legacy SPRD HAL sometimes invokes callbacks with a NULL
     * callback cookie instead of the user pointer supplied here.  Its
     * camera implementation is effectively singleton, so retain the
     * currently active wrapper as a compatibility fallback.
     */
    set_active_callback_context(w);

    if (w->vendor->ops->set_callbacks != NULL) {
        /*
         * Important: the vendor HAL receives 'w' as its callback user.
         * Our callbacks translate that back to framework_user.
         */
        w->vendor->ops->set_callbacks(
                w->vendor,
                wrapper_notify_cb,
                wrapper_data_cb,
                wrapper_data_cb_timestamp,
                wrapper_get_memory,
                w);
    }
}

static void camera_enable_msg_type(camera_device_t *device, int32_t msg_type)
{
    if (!valid_device(device, __func__))
        return;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->enable_msg_type != NULL)
        w->vendor->ops->enable_msg_type(w->vendor, msg_type);
}

static void camera_disable_msg_type(camera_device_t *device, int32_t msg_type)
{
    if (!valid_device(device, __func__))
        return;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->disable_msg_type != NULL)
        w->vendor->ops->disable_msg_type(w->vendor, msg_type);
}

static int camera_msg_type_enabled(camera_device_t *device, int32_t msg_type)
{
    if (!valid_device(device, __func__))
        return 0;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->msg_type_enabled == NULL)
        return 0;

    return w->vendor->ops->msg_type_enabled(w->vendor, msg_type);
}

static int camera_start_preview(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->start_preview == NULL)
        return -ENOSYS;

    int ret = w->vendor->ops->start_preview(w->vendor);
    if (ret != 0)
        ALOGE("start_preview id=%d failed: %d", w->id, ret);
    return ret;
}

static void camera_stop_preview(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->stop_preview != NULL)
        w->vendor->ops->stop_preview(w->vendor);
}

static int camera_preview_enabled(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return 0;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->preview_enabled == NULL)
        return 0;

    return w->vendor->ops->preview_enabled(w->vendor);
}

static int camera_store_meta_data_in_buffers(
        camera_device_t *device, int enable)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    /*
     * The stock legacy SPRD HAL uses the old CameraSource metadata ABI.
     * Android 9 cannot consume that ABI directly.
     *
     * There is another vendor quirk: startRecording() refuses to start
     * unless the vendor metadata heap has first been allocated
     * (mMetaBufCount >= kPreviewBufferCount), even when actual recording
     * data is going to be delivered as raw YUV.
     *
     * Prime the vendor metadata heap once, then immediately disable its
     * metadata mode. The vendor disable call returns INVALID_OPERATION,
     * but it still sets mIsStoreMetaData=false and leaves mMetaBufCount
     * populated.
     *
     * Finally report metadata mode as unsupported to Android so
     * CameraSource falls back to DATA_CALLBACK_YUV.
     */
    if (enable) {
        if (w->vendor->ops->store_meta_data_in_buffers == NULL) {
            ALOGW("store_meta_data_in_buffers id=%d: "
                  "vendor metadata op missing, forcing YUV fallback",
                  w->id);
            return -ENOSYS;
        }

        int prime_ret =
            w->vendor->ops->store_meta_data_in_buffers(
                    w->vendor, 1);

        if (prime_ret != 0) {
            ALOGE("store_meta_data_in_buffers id=%d: "
                  "failed to prime vendor metadata heap: %d",
                  w->id, prime_ret);

            return -ENOSYS;
        }

        (void)w->vendor->ops->store_meta_data_in_buffers(
                w->vendor, 0);

        ALOGI("metadata mode unsupported for id=%d; using raw YUV",
              w->id);
        return -ENOSYS;
    }

    /*
     * Android calls us again with enable=0 after the metadata request
     * fails. Ensure the vendor remains in raw-YUV mode, but deliberately
     * ignore its INVALID_OPERATION result.
     */
    if (w->vendor->ops->store_meta_data_in_buffers != NULL) {
        (void)w->vendor->ops->store_meta_data_in_buffers(
                w->vendor, 0);
    }

    return 0;
}

static int camera_start_recording(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->start_recording == NULL)
        return -ENOSYS;

    int ret = w->vendor->ops->start_recording(w->vendor);
    if (ret != 0)
        ALOGE("start_recording id=%d failed: %d", w->id, ret);
    return ret;
}

static void camera_stop_recording(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->stop_recording != NULL)
        w->vendor->ops->stop_recording(w->vendor);
}

static int camera_recording_enabled(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return 0;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->recording_enabled == NULL)
        return 0;

    return w->vendor->ops->recording_enabled(w->vendor);
}

static void camera_release_recording_frame(
        camera_device_t *device, const void *opaque)
{
    if (!valid_device(device, __func__))
        return;

    wrapper_camera_device_t *w =
            wrapper_from_device(device);

    if (w->vendor->ops->release_recording_frame == NULL)
        return;

    const void *vendor_opaque =
        translate_recording_opaque(w, opaque);

    w->vendor->ops->release_recording_frame(
            w->vendor,
            vendor_opaque);
}

static int camera_auto_focus(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->auto_focus == NULL)
        return -ENOSYS;

    int ret = w->vendor->ops->auto_focus(w->vendor);
    if (ret != 0)
        ALOGE("auto_focus id=%d failed: %d", w->id, ret);
    return ret;
}

static int camera_cancel_auto_focus(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->cancel_auto_focus == NULL)
        return -ENOSYS;

    int ret = w->vendor->ops->cancel_auto_focus(w->vendor);
    if (ret != 0)
        ALOGE("cancel_auto_focus id=%d failed: %d", w->id, ret);
    return ret;
}

static int camera_take_picture(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->take_picture == NULL)
        return -ENOSYS;

    int ret = w->vendor->ops->take_picture(w->vendor);
    if (ret != 0)
        ALOGE("take_picture id=%d failed: %d", w->id, ret);
    return ret;
}

static int camera_cancel_picture(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->cancel_picture == NULL)
        return -ENOSYS;

    int ret = w->vendor->ops->cancel_picture(w->vendor);
    if (ret != 0)
        ALOGE("cancel_picture id=%d failed: %d", w->id, ret);
    return ret;
}

static int camera_set_parameters(
        camera_device_t *device, const char *params)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->set_parameters == NULL)
        return -ENOSYS;
    int ret = w->vendor->ops->set_parameters(w->vendor, params);
    if (ret != 0)
        ALOGE("set_parameters id=%d failed: %d", w->id, ret);
    return ret;
}

static char *camera_get_parameters(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return NULL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->get_parameters == NULL)
        return NULL;
    char *parameters = w->vendor->ops->get_parameters(w->vendor);
#ifdef SPRD_CAMERA_TORCH_PATH
    if (!parameters)
        return nullptr;

    // CameraProviderManager detects a HAL1 flash unit from the advertised
    // modes, even when the module exposes a dedicated set_torch_mode API.
    static const char kFlashModes[] = "flash-mode-values=";
    static const char kAddKey[] = "flash-mode-values=off,torch";
    size_t len = strlen(parameters);
    // Worst case: append ";" + kAddKey, or insert ",torch".
    char *result = static_cast<char *>(malloc(len + sizeof(kAddKey) + 2));
    if (result)
        memcpy(result, parameters, len + 1);

    if (w->vendor->ops->put_parameters)
        w->vendor->ops->put_parameters(w->vendor, parameters);
    else
        free(parameters);

    if (!result)
        return nullptr;

    if (w->id == 0) {
        char *key = strstr(result, kFlashModes);
        if (key == nullptr) {
            if (len > 0 && result[len - 1] != ';')
                result[len++] = ';';
            memcpy(result + len, kAddKey, sizeof(kAddKey));
        } else {
            char *values = key + sizeof(kFlashModes) - 1;
            char *end = strchr(values, ';');
            if (end == nullptr)
                end = result + len;
            bool has_torch = false;
            for (char *t = strstr(values, "torch"); t != nullptr && t < end;
                 t = strstr(t + 1, "torch")) {
                has_torch = true;
                break;
            }
            if (!has_torch) {
                memmove(end + 6, end, strlen(end) + 1);
                memcpy(end, ",torch", 6);
            }
        }
    }
    return result;
#else
    return parameters;
#endif
}

static void camera_put_parameters(
        camera_device_t *device, char *params)
{
#ifdef SPRD_CAMERA_TORCH_PATH
    free(params);
#else
    if (!valid_device(device, __func__))
        return;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->put_parameters != NULL)
        w->vendor->ops->put_parameters(w->vendor, params);
#endif
}

static int camera_send_command(
        camera_device_t *device, int32_t cmd, int32_t arg1, int32_t arg2)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->send_command == NULL)
        return -ENOSYS;

    return w->vendor->ops->send_command(
            w->vendor, cmd, arg1, arg2);
}

static void camera_release(camera_device_t *device)
{
    if (!valid_device(device, __func__))
        return;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->released) {
        ALOGW("release id=%d already released", w->id);
        return;
    }

    if (w->vendor->ops->release != NULL)
        w->vendor->ops->release(w->vendor);

    w->released = 1;
}

static int camera_dump(camera_device_t *device, int fd)
{
    if (!valid_device(device, __func__))
        return -EINVAL;

    wrapper_camera_device_t *w = wrapper_from_device(device);

    if (w->vendor->ops->dump == NULL)
        return 0;

    return w->vendor->ops->dump(w->vendor, fd);
}

static camera_device_ops_t gWrapperCameraOps = {
    .set_preview_window = camera_set_preview_window,
    .set_callbacks = camera_set_callbacks,
    .enable_msg_type = camera_enable_msg_type,
    .disable_msg_type = camera_disable_msg_type,
    .msg_type_enabled = camera_msg_type_enabled,
    .start_preview = camera_start_preview,
    .stop_preview = camera_stop_preview,
    .preview_enabled = camera_preview_enabled,
    .store_meta_data_in_buffers = camera_store_meta_data_in_buffers,
    .start_recording = camera_start_recording,
    .stop_recording = camera_stop_recording,
    .recording_enabled = camera_recording_enabled,
    .release_recording_frame = camera_release_recording_frame,
    .auto_focus = camera_auto_focus,
    .cancel_auto_focus = camera_cancel_auto_focus,
    .take_picture = camera_take_picture,
    .cancel_picture = camera_cancel_picture,
    .set_parameters = camera_set_parameters,
    .get_parameters = camera_get_parameters,
    .put_parameters = camera_put_parameters,
    .send_command = camera_send_command,
    .release = camera_release,
    .dump = camera_dump,
};

/********************************************************************
 * Device/module bridge
 ********************************************************************/

static int camera_device_close(hw_device_t *device)
{
    if (device == NULL)
        return -EINVAL;

    wrapper_camera_device_t *w =
            reinterpret_cast<wrapper_camera_device_t *>(device);
    if (wrapper_is_closed(w))
        return -EINVAL;

    int ret = 0;

    /*
     * The stock legacy SPRD HAL can issue request_memory from a worker thread
     * while common.close() is still running, and may pass a NULL callback
     * cookie.  Keep this context active until vendor close has returned.
     *
     * The HAL can also issue late callbacks around close, so keep the
     * wrapper allocation alive after vendor close. Once close returns, mark
     * it closed and remove it from the NULL-cookie fallback slot.
     */
    if (w->vendor != NULL && w->vendor->common.close != NULL)
        ret = w->vendor->common.close(&w->vendor->common);

    __atomic_store_n(&w->closed, 1, __ATOMIC_RELEASE);
    clear_active_callback_context(w);

#ifdef SPRD_CAMERA_TORCH_PATH
    release_camera();
#endif

    if (ret != 0)
        ALOGE("camera id=%d close failed: %d", w->id, ret);
    else
        ALOGI("camera id=%d closed", w->id);

    return ret;
}

static int camera_device_open(
        const hw_module_t *module,
        const char *name,
        hw_device_t **device)
{
    if (module == NULL || name == NULL || device == NULL)
        return -EINVAL;

    *device = NULL;

    int ret = check_vendor_module();
    if (ret != 0)
        return ret;

    if (gVendorModule->common.methods == NULL ||
        gVendorModule->common.methods->open == NULL) {
        ALOGE("stock HAL has no module open() method");
        return -ENOSYS;
    }

#ifdef SPRD_CAMERA_TORCH_PATH
    ret = reserve_camera();
    if (ret != 0)
        return ret;
#endif

    hw_device_t *vendor_hw_device = NULL;

    ret = gVendorModule->common.methods->open(
            &gVendorModule->common, name, &vendor_hw_device);

    if (ret != 0 || vendor_hw_device == NULL) {
        ALOGE("stock open('%s') failed ret=%d device=%p",
              name, ret, vendor_hw_device);
#ifdef SPRD_CAMERA_TORCH_PATH
        release_camera();
#endif
        return ret != 0 ? ret : -ENODEV;
    }

    camera_device_t *vendor_device =
            reinterpret_cast<camera_device_t *>(vendor_hw_device);

    if (vendor_device->ops == NULL) {
        ALOGE("stock open('%s') returned device without ops", name);
        if (vendor_hw_device->close != NULL)
            vendor_hw_device->close(vendor_hw_device);
#ifdef SPRD_CAMERA_TORCH_PATH
        release_camera();
#endif
        return -ENODEV;
    }

    wrapper_camera_device_t *w =
            reinterpret_cast<wrapper_camera_device_t *>(
                    calloc(1, sizeof(wrapper_camera_device_t)));

    if (w == NULL) {
        if (vendor_hw_device->close != NULL)
            vendor_hw_device->close(vendor_hw_device);
#ifdef SPRD_CAMERA_TORCH_PATH
        release_camera();
#endif
        return -ENOMEM;
    }

    w->id = atoi(name);
    w->vendor = vendor_device;
    w->released = 0;
    __atomic_store_n(&w->closed, 0, __ATOMIC_RELAXED);

    w->base.common.tag = HARDWARE_DEVICE_TAG;
    w->base.common.version = vendor_device->common.version;
    w->base.common.module = const_cast<hw_module_t *>(module);
    w->base.common.close = camera_device_close;
    w->base.ops = &gWrapperCameraOps;
    w->base.priv = NULL;

    *device = &w->base.common;

    ALOGI("camera id=%d opened", w->id);

    return 0;
}

static int camera_get_number_of_cameras()
{
    int ret = check_vendor_module();
    if (ret != 0)
        return 0;

    if (gVendorModule->get_number_of_cameras == NULL) {
        ALOGE("stock HAL has no get_number_of_cameras()");
        return 0;
    }

    return gVendorModule->get_number_of_cameras();
}

static int camera_get_camera_info(int camera_id, camera_info *info)
{
    if (info == NULL)
        return -EINVAL;

    int ret = check_vendor_module();
    if (ret != 0)
        return ret;

    if (gVendorModule->get_camera_info == NULL) {
        ALOGE("stock HAL has no get_camera_info()");
        return -ENOSYS;
    }

    memset(info, 0, sizeof(*info));

    ret = gVendorModule->get_camera_info(camera_id, info);

    if (ret != 0)
        ALOGE("get_camera_info id=%d ret=%d", camera_id, ret);

#ifdef SPRD_CAMERA_TORCH_PATH
    // The upgraded module still wraps a HAL1 camera device.
    info->device_version = CAMERA_DEVICE_API_VERSION_1_0;
    info->static_camera_characteristics = nullptr;
    info->resource_cost = 100;
    info->conflicting_devices = nullptr;
    info->conflicting_devices_length = 0;
#endif

    return ret;
}

static hw_module_methods_t gCameraModuleMethods = {
    .open = camera_device_open,
};

extern "C" camera_module_t HAL_MODULE_INFO_SYM = {
    .common = {
        .tag = HARDWARE_MODULE_TAG,
#ifdef SPRD_CAMERA_TORCH_PATH
        .module_api_version = CAMERA_MODULE_API_VERSION_2_4,
#else
        .module_api_version = CAMERA_MODULE_API_VERSION_1_0,
#endif
        .hal_api_version = HARDWARE_HAL_API_VERSION,
        .id = CAMERA_HARDWARE_MODULE_ID,
        .name = "Legacy Spreadtrum Camera HAL1 Wrapper",
        .author = "LineageOS",
        .methods = &gCameraModuleMethods,
        .dso = NULL,
        .reserved = {0},
    },
    .get_number_of_cameras = camera_get_number_of_cameras,
    .get_camera_info = camera_get_camera_info,
#ifdef SPRD_CAMERA_TORCH_PATH
    .set_callbacks = camera_set_module_callbacks,
    .set_torch_mode = camera_set_torch_mode,
    .init = camera_module_init,
#endif
};
