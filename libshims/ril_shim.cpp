/*
 * Copyright (C) 2015 The CyanogenMod Project
 * Copyright (C) 2018 The LineageOS Project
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

#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <iostream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#define LOG_NDEBUG 0
#define LOG_TAG "RIL_SHIM"
#include <cutils/log.h>
#include <binder/Parcel.h>
#include <binder/ProcessState.h>

#ifndef PROPERTY_VALUE_MAX
#define PROPERTY_VALUE_MAX 92
#endif

static int (*real_property_get)(const char*, char*, const char*) =
    (int (*)(const char*, char*, const char*)) dlsym(RTLD_NEXT, "property_get");

static int (*real_property_set)(const char *, const char *) =
    (int (*)(const char*, const char*)) dlsym(RTLD_NEXT, "property_set");

static int (*real_strncmp)(const char*, const char *, size_t) =
    (int (*)(const char*, const char *, size_t)) dlsym(RTLD_NEXT, "strncmp");

static void (*real_acquire_object)(const android::sp<android::ProcessState>& proc,
        const flat_binder_object& obj, const void* who, size_t* outAshmemSize) =
    (void (*)(const android::sp<android::ProcessState>& proc, const flat_binder_object& obj, const void* who, size_t* outAshmemSize))
            dlsym(RTLD_NEXT, "_ZN7android14acquire_objectERKNS_2spINS_12ProcessStateEEERK18flat_binder_objectPKvPj");

static std::vector<std::string> split(const std::string &, char);

static std::string concat(const std::vector<std::string> &, char);

/* { RIL_KEYS, { ANDROID_KEY, ANDROID_VALUE_INDEXES } } */
static std::unordered_map<std::string, std::pair<std::string, size_t>> KEY_MAP
{
    { "gsm.operator.numeric",
            { "gsm.operator.numeric", 0 } },
    { "gsm.operator.numeric2",
            { "gsm.operator.numeric", 1 } },
    { "gsm.sim.operator.numeric",
            { "gsm.sim.operator.numeric", 0 } },
    { "gsm.sim.operator.numeric2",
            { "gsm.sim.operator.numeric", 1 } },
    { "gsm.network.type",
            { "gsm.network.type", 0 } },
    { "gsm.network.type2",
            { "gsm.network.type", 1 } },
};

/** status_t Parcel::writeString16() */
extern "C" int _ZN7android6Parcel13writeString16EPKDsj();
extern "C" int _ZN7android6Parcel13writeString16EPKtj()
{
    return _ZN7android6Parcel13writeString16EPKDsj();
}

/*
 * strdup8to16() from libcutils' jstring.h, removed in Android 11 and
 * still imported by libreference-ril_sp.so. Same contract as the old
 * libcutils version: returns a malloc()ed UTF-16 copy of a UTF-8 string,
 * not NUL-terminated, and stores its length in code units in *out_len.
 * 4-byte sequences become surrogate pairs.
 */
static size_t utf8_to_utf16(char16_t *dst, const char *src)
{
    const unsigned char *p = (const unsigned char *) src;
    size_t n = 0;

    while (*p) {
        uint32_t c = *p++;
        int extra = 0;

        if (c >= 0xf0) {
            c &= 0x07; extra = 3;
        } else if (c >= 0xe0) {
            c &= 0x0f; extra = 2;
        } else if (c >= 0xc0) {
            c &= 0x1f; extra = 1;
        }
        /* a stray continuation byte (0x80-0xbf) passes through as itself */

        while (extra-- > 0 && (*p & 0xc0) == 0x80)
            c = (c << 6) | (*p++ & 0x3f);

        if (c > 0xffff) {
            c -= 0x10000;
            if (dst) {
                dst[n] = (char16_t) (0xd800 | (c >> 10));
                dst[n + 1] = (char16_t) (0xdc00 | (c & 0x3ff));
            }
            n += 2;
        } else {
            if (dst)
                dst[n] = (char16_t) c;
            n++;
        }
    }
    return n;
}

extern "C" char16_t *strdup8to16(const char *s, size_t *out_len)
{
    char16_t *ret;
    size_t len;

    if (s == NULL)
        return NULL;

    len = utf8_to_utf16(NULL, s);
    if (len > SIZE_MAX / sizeof(char16_t))
        return NULL;

    /* no terminator: UTF-16 strings here are length-counted */
    ret = (char16_t *) malloc(sizeof(char16_t) * (len ? len : 1));
    if (ret == NULL)
        return NULL;

    utf8_to_utf16(ret, s);
    if (out_len)
        *out_len = len;
    return ret;
}

/** void acquire_object() */
extern "C" void _ZN7android14acquire_objectERKNS_2spINS_12ProcessStateEEERK18flat_binder_objectPKvPj(
        const android::sp<android::ProcessState>& proc, const flat_binder_object& obj, const void* who, size_t* /* outAshmemSize */)
{
    real_acquire_object(proc, obj, who, NULL);
}

/** property_get() */
extern "C" int ____prop_get(const char *key, char *value, const char *default_value)
{
    auto search = KEY_MAP.find(key);
    if (search != KEY_MAP.end()) {
        std::string actual_key = (*search).second.first;
        size_t index = (*search).second.second;
        if (real_property_get(actual_key.c_str(), value, default_value) > 0) {
            std::vector<std::string> v = split(value, ',');
            if (index < v.size())
                strcpy(value, v[index].c_str());
            else
                strcpy(value, default_value);
        }
        return strlen(value);
    }
    return real_property_get(key, value, default_value);
}

/** property_set() */
extern "C" int ____prop_set(const char *key, const char *value)
{
    auto search = KEY_MAP.find(key);
    if (search != KEY_MAP.end()) {
        std::string actual_key = (*search).second.first;
        size_t index = (*search).second.second;
        char tmp[PROPERTY_VALUE_MAX];
        if (real_property_get(actual_key.c_str(), tmp, "") >= 0) {
            std::vector<std::string> v = split(tmp, ',');
            if (!(index < v.size()))
                v.resize(index + 1);
            v[index] = value;
            std::string actual_value = concat(v, ',');
            return real_property_set(actual_key.c_str(), actual_value.c_str());
        }
    }
    return real_property_set(key, value);
}

/** strncmp() */
extern "C" int __sncmp(const char *s1, const char *s2, size_t n)
{
    return real_strncmp("GLB", s2, 3) == 0 ? 0 : real_strncmp(s1, s2, n);
}

std::vector<std::string> split(const std::string &s, char delim)
{
    std::vector<std::string> result;
    std::stringstream ss;
    ss.str(s);
    std::string item;
    while (getline(ss, item, delim)) result.push_back(item);
    return result;
}

std::string concat(const std::vector<std::string> &v, char delim)
{
    if (v.size()) {
        auto s = *v.begin();
        for (auto i = v.begin() + 1; i != v.end(); ++i) {
            s += delim;
            s += *i;
        }
        return s;
    }
    return std::string();
}
