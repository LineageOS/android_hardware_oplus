# hardware/oplus

## Soong options

| Namespace | Variable | Description | Default |
| --------- | -------- | ----------- | ------- |
| OPLUS_LINEAGE_LIVEDISPLAY_HAL | ENABLE_AB | Enable AdaptiveBacklight feature | false |
| OPLUS_LINEAGE_LIVEDISPLAY_HAL | ENABLE_AF | Enable AntiFlicker feature | false |
| OPLUS_LINEAGE_LIVEDISPLAY_HAL | ENABLE_DM | Enable DisplayModes feature | false |
| OPLUS_LINEAGE_LIVEDISPLAY_HAL | ENABLE_PA | Enable PictureAdjustment feature | true |
| OPLUS_LINEAGE_LIVEDISPLAY_HAL | ENABLE_SE | Enable SunlightEnhancement feature | true |
| OPLUS_LINEAGE_TOUCH_HAL | ENABLE_GM | Enable GloveMode feature | false |
| OPLUS_LINEAGE_TOUCH_HAL | ENABLE_HTPR | Enable HighTouchPollingRate feature | true |
| OPLUS_LINEAGE_TOUCH_HAL | ENABLE_TG | Enable TouchscreenGesture feature | true |
| OPLUS_LINEAGE_TOUCH_HAL | GESTURE_ENABLE_INDEP_NODES | Space-separated gesture mask node paths, used when USE_OPLUSTOUCH is false | /proc/touchpanel/double_tap_enable_indep |
| OPLUS_LINEAGE_TOUCH_HAL | HTPR_ENABLE_NODE | HighTouchPollingRate enable node | GAME_SWITCH_ENABLE_NODE |
| OPLUS_LINEAGE_TOUCH_HAL | HTPR_ENABLE_VALUE | HighTouchPollingRate enable value | 1 |
| OPLUS_LINEAGE_TOUCH_HAL | INCLUDE_DIR | Device specific include dir path | |
| OPLUS_LINEAGE_TOUCH_HAL | USE_OPLUSTOUCH | Use and interface with stock OplusTouch | false |
| OPLUS_LINEAGE_VIBRATOR_HAL | INCLUDE_DIR | Device specific include dir path | |
| OPLUS_LINEAGE_VIBRATOR_HAL | LEGACY_RICHTAP | Enable the legacy RichTap path for V4 and older blobs | false |
| OPLUS_LINEAGE_VIBRATOR_HAL | USE_EFFECT_STREAM | Enable effect stream feature | false |
| OPLUS_SENSORS | BACKEND_SUBHAL_LIB_NAME | Oplus Sensors SubHAL backend library name | sensors.qsh.so |
| OPLUS_SENSORS | ENABLE_FUSIONLIGHT | Enable FusionLight plugin | false |
| OPLUS_SENSORS | ENABLE_PEDOMETER_MINUTE | Enable pedometer_minute plugin | false |
