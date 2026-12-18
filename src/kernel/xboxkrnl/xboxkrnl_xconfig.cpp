/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

// Disable warnings about unused parameters for kernel functions
#pragma GCC diagnostic ignored "-Wunused-parameter"

#include <rex/cvar.h>
#include <rex/kernel/xboxkrnl/private.h>
#include <rex/logging.h>
#include <rex/hook.h>
#include <rex/types.h>
#include <rex/system/flags.h>
#include <rex/system/kernel_state.h>
#include <rex/system/user_module.h>
#include <rex/system/xtypes.h>

#include <cstring>
#include <ctime>
#if defined(_WIN32)
#include <windows.h>
#endif

// The console's dashboard time zone. A 360 keeps UTC and the games show local time through these
// settings; returning 0 for all of them made every game show UTC (Top Spin 3: a save made at 21:04
// EST listed as "Last Saved 02:04").
REXCVAR_DEFINE_BOOL(xconfig_time_zone_from_host, true, "Kernel",
                    "Report the PC's time zone as the console's (false: UTC, the old behaviour)");

namespace rex::kernel::xboxkrnl {

namespace {
// XCONFIG_USER_TIME_ZONE_* values for settings 1..7: bias (minutes, UTC = local + bias), standard
// and daylight names (4 characters), dates ({month, week of month, day of week, hour}) and biases.
bool HostTimeZoneSetting(uint16_t setting, uint8_t out[4]) {
  std::memset(out, 0, 4);
#if defined(_WIN32)
  TIME_ZONE_INFORMATION tz = {};
  if (GetTimeZoneInformation(&tz) == TIME_ZONE_ID_INVALID) return false;
  auto put_name = [&](const WCHAR* name) {
    for (int i = 0; i < 4 && name[i]; ++i) out[i] = name[i] < 0x80 ? char(name[i]) : '?';
  };
  auto put_date = [&](const SYSTEMTIME& d) {
    out[0] = uint8_t(d.wMonth);
    out[1] = uint8_t(d.wDay);
    out[2] = uint8_t(d.wDayOfWeek);
    out[3] = uint8_t(d.wHour);
  };
  switch (setting) {
    case 1: memory::store_and_swap<uint32_t>(out, uint32_t(tz.Bias)); return true;
    case 2: put_name(tz.StandardName); return true;
    case 3: put_name(tz.DaylightName); return true;
    case 4: put_date(tz.StandardDate); return true;
    case 5: put_date(tz.DaylightDate); return true;
    case 6: memory::store_and_swap<uint32_t>(out, uint32_t(tz.StandardBias)); return true;
    case 7: memory::store_and_swap<uint32_t>(out, uint32_t(tz.DaylightBias)); return true;
  }
  return false;
#else
  // The current offset only (no daylight rules): right for today's date.
  std::time_t now = std::time(nullptr);
  std::tm local = {};
  localtime_r(&now, &local);
  if (setting == 1) {
    memory::store_and_swap<uint32_t>(out, uint32_t(int32_t(-local.tm_gmtoff / 60)));
  }
  return true;
#endif
}
}  // namespace

X_STATUS xeExGetXConfigSetting(uint16_t category, uint16_t setting, void* buffer,
                               uint16_t buffer_size, uint16_t* required_size) {
  uint16_t setting_size = 0;
  alignas(uint32_t) uint8_t value[4];

  // TODO(benvanik): have real structs here that just get copied from.
  // https://free60project.github.io/wiki/XConfig.html
  // https://github.com/oukiar/freestyledash/blob/master/Freestyle/Tools/Generic/ExConfig.h
  switch (category) {
    case 0x0002:
      // XCONFIG_SECURED_CATEGORY
      switch (setting) {
        case 0x0002:  // XCONFIG_SECURED_AV_REGION
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0x00001000);  // USA/Canada
          break;
        default:
          REXKRNL_WARN("Unimplemented XConfig SECURED setting 0x{:04X}", setting);
          return X_STATUS_INVALID_PARAMETER_2;
      }
      break;
    case 0x0003:
      // XCONFIG_USER_CATEGORY
      switch (setting) {
        case 0x0001:  // XCONFIG_USER_TIME_ZONE_BIAS
        case 0x0002:  // XCONFIG_USER_TIME_ZONE_STD_NAME
        case 0x0003:  // XCONFIG_USER_TIME_ZONE_DLT_NAME
        case 0x0004:  // XCONFIG_USER_TIME_ZONE_STD_DATE
        case 0x0005:  // XCONFIG_USER_TIME_ZONE_DLT_DATE
        case 0x0006:  // XCONFIG_USER_TIME_ZONE_STD_BIAS
        case 0x0007:  // XCONFIG_USER_TIME_ZONE_DLT_BIAS
          setting_size = 4;
          if (!REXCVAR_GET(xconfig_time_zone_from_host) ||
              !HostTimeZoneSetting(setting, value)) {
            memory::store_and_swap<uint32_t>(value, 0);
          }
          break;
        case 0x0009:  // XCONFIG_USER_LANGUAGE
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, REXCVAR_GET(user_language));
          break;
        case 0x000A:  // XCONFIG_USER_VIDEO_FLAGS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0x00040000);
          break;
        case 0x000B:  // XCONFIG_USER_AUDIO_FLAGS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0x00010001);
          break;
        case 0x000C:  // XCONFIG_USER_RETAIL_FLAGS
          setting_size = 4;
          memory::store_and_swap<uint32_t>(value, 0x40);
          break;
        case 0x000E:  // XCONFIG_USER_COUNTRY
          setting_size = 1;
          value[0] = static_cast<uint8_t>(REXCVAR_GET(user_country));
          break;
        case 0x0019:  // XCONFIG_USER_PC_FLAGS
          setting_size = 1;
          // XBLAllowed | XBLMembershipCreationAllowed
          value[0] = 0x03;
          break;
        default:
          REXKRNL_WARN("Unimplemented XConfig USER setting 0x{:04X}", setting);
          return X_STATUS_INVALID_PARAMETER_2;
      }
      break;
    default:
      REXKRNL_WARN("Unimplemented XConfig category 0x{:04X}", category);
      return X_STATUS_INVALID_PARAMETER_1;
  }

  if (buffer) {
    if (buffer_size < setting_size) {
      return X_STATUS_BUFFER_TOO_SMALL;
    }
    std::memcpy(buffer, value, setting_size);
  } else {
    if (buffer_size) {
      return X_STATUS_INVALID_PARAMETER_3;
    }
  }

  if (required_size) {
    *required_size = setting_size;
  }

  return X_STATUS_SUCCESS;
}

u32 ExGetXConfigSetting_entry(u16 category, u16 setting, mapped_void buffer_ptr, u16 buffer_size,
                              mapped_u16 required_size_ptr) {
  uint16_t required_size = 0;
  X_STATUS result =
      xeExGetXConfigSetting(category, setting, buffer_ptr, buffer_size, &required_size);

  if (required_size_ptr) {
    *required_size_ptr = required_size;
  }

  return result;
}

}  // namespace rex::kernel::xboxkrnl

REX_EXPORT(__imp__ExGetXConfigSetting, rex::kernel::xboxkrnl::ExGetXConfigSetting_entry)
REX_EXPORT_STUB(__imp__ExSetXConfigSetting);
