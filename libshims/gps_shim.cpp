/*
 * Copyright (C) 2016 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <stdlib.h>

#include <binder/IServiceManager.h>
#include <openssl/base.h>
#include <sensor/Sensor.h>
#include <sensor/SensorManager.h>
#include <utils/Mutex.h>

using android::Sensor;
using android::SensorEventQueue;
using android::SensorManager;
using android::sp;
using android::String16;

// The KitKat blob instantiates its own Singleton<SensorManager> and allocates
// the old SensorManager size. Keep that object as a token and use the Pie
// SensorManager instance for every method imported by gpsd.
android::Mutex legacy_sensor_lock
        asm("_ZN7android9SingletonINS_13SensorManagerEE5sLockE");
SensorManager *legacy_sensor_instance
        asm("_ZN7android9SingletonINS_13SensorManagerEE9sInstanceE") = nullptr;

static SensorManager *get_sensor_manager()
{
    // gpsd can start before system_server publishes SensorService.
    if (!android::defaultServiceManager()->checkService(String16("sensorservice")))
        return nullptr;
    return &SensorManager::getInstanceForPackage(String16());
}

extern "C" SensorManager *legacy_sensor_constructor(SensorManager *)
        asm("_ZN7android13SensorManagerC1Ev");
SensorManager *legacy_sensor_constructor(SensorManager *instance)
{
    return instance;
}

extern "C" ssize_t legacy_sensor_list(const SensorManager *, const Sensor *const **)
        asm("_ZNK7android13SensorManager13getSensorListEPPKPKNS_6SensorE");
ssize_t legacy_sensor_list(const SensorManager *, const Sensor *const **list)
{
    SensorManager *manager = get_sensor_manager();
    if (manager)
        return manager->getSensorList(list);

    *list = nullptr;
    return 0;
}

extern "C" const Sensor *legacy_default_sensor(SensorManager *, int)
        asm("_ZN7android13SensorManager16getDefaultSensorEi");
const Sensor *legacy_default_sensor(SensorManager *instance, int type)
{
    const Sensor *const *list = nullptr;
    const ssize_t count = legacy_sensor_list(instance, &list);
    // Keep the KitKat selection rule of returning the first matching sensor.
    for (ssize_t i = 0; i < count; ++i) {
        if (list[i]->getType() == type)
            return list[i];
    }
    return nullptr;
}

sp<SensorEventQueue> legacy_sensor_queue(SensorManager *)
        asm("_ZN7android13SensorManager16createEventQueueEv");
sp<SensorEventQueue> legacy_sensor_queue(SensorManager *)
{
    SensorManager *manager = get_sensor_manager();
    if (manager)
        return manager->createEventQueue();

    return nullptr;
}

extern "C" void *CRYPTO_malloc(int num, const char *file, int line);
extern "C" void *CRYPTO_malloc(int num, const char *file, int line) {
    (void)file;
    (void)line;
    return num <= 0 ? NULL : malloc(num);
}

extern "C" long SSL_CTX_ctrl(SSL_CTX *ctx, int cmd, long larg, void *parg) {
    (void)ctx;
    (void)cmd;
    (void)larg;
    (void)parg;
    return 0;
}
