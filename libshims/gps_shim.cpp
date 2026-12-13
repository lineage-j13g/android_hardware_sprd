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
#include <malloc.h>
#include <openssl/base.h>
#include <sensor/SensorEventQueue.h>
#include <sensor/SensorManager.h>

extern "C" int _ZN7android13SensorManager5sLockE;
extern "C" int _ZN7android9SingletonINS_13SensorManagerEE5sLockE = _ZN7android13SensorManager5sLockE;

extern "C" int _ZN7android13SensorManager17sPackageInstancesE;
extern "C" int _ZN7android9SingletonINS_13SensorManagerEE9sInstanceE = _ZN7android13SensorManager17sPackageInstancesE;

extern "C" int _ZN7android13SensorManagerD1Ev();
extern "C" int _ZN7android13SensorManagerC1Ev() {
    return _ZN7android13SensorManagerD1Ev();
}

android::sp<android::SensorEventQueue> legacyCreateEventQueue(android::SensorManager* manager)
    __asm__("_ZN7android13SensorManager16createEventQueueEv");

android::sp<android::SensorEventQueue> legacyCreateEventQueue(android::SensorManager* manager) {
    return manager->createEventQueue();
}

extern "C" int _ZN7android13SensorManager13getSensorListEPPKPKNS_6SensorE();
extern "C" int _ZNK7android13SensorManager13getSensorListEPPKPKNS_6SensorE() {
    return _ZN7android13SensorManager13getSensorListEPPKPKNS_6SensorE();
}

extern "C" int _ZN7android13SensorManager17assertStateLockedEv();
extern "C" int _ZNK7android13SensorManager17assertStateLockedEv() {
    return _ZN7android13SensorManager17assertStateLockedEv();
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

/* /system/vendor/bin/gpsd was linked against an OpenSSL that still exported
 * SSLv3_client_method().  BoringSSL dropped SSLv3 entirely, so gpsd dies at
 * load time with
 *     CANNOT LINK EXECUTABLE: cannot locate symbol "SSLv3_client_method"
 * and init respawns it every 5 seconds forever.  Hand it the modern
 * version-negotiating client method instead; SSLv3 itself is long dead and
 * nothing sane on the other end would accept it anyway.
 */
extern "C" const SSL_METHOD *TLS_client_method(void);
extern "C" const SSL_METHOD *SSLv3_client_method(void) {
    return TLS_client_method();
}
