/*
 * java.c -- FalsoJNI side of com.taleworlds.mbwarband.MBNativeActivity
 *
 * Field and method names come from the game's classes.dex (v1.071).
 * The engine reads these through activity->env on the activity object.
 */

#include <falso_jni/FalsoJNI.h>
#include <falso_jni/FalsoJNI_Impl.h>
#include <falso_jni/FalsoJNI_Logger.h>

#include "ime.h"

/*
 * JNI Methods
 */

static void noop_void(jmethodID id, va_list args) {}
static jint ret0_int(jmethodID id, va_list args) { return 0; }
static jobject dummy_obj(jmethodID id, va_list args) { return (jobject)0x42424242; }
static void show_keyboard(jmethodID id, va_list args) { ime_show(); }
static void hide_keyboard(jmethodID id, va_list args) { ime_hide(); }

NameToMethodID nameToMethodId[] = {
    { 100, "mount_obb_files", METHOD_TYPE_VOID },   // OBBs are pre-extracted
    { 101, "play_intro_video", METHOD_TYPE_VOID },  // MBVideoActivity: skipped
    { 102, "pause_app", METHOD_TYPE_VOID },
    { 103, "check_strict", METHOD_TYPE_VOID },      // license check: skipped
    { 104, "getSystemService", METHOD_TYPE_OBJECT },
    { 105, "getDefaultDisplay", METHOD_TYPE_OBJECT },
    { 106, "getRotation", METHOD_TYPE_INT },        // ROTATION_0
    { 107, "get_unicode_char", METHOD_TYPE_INT },   // no caller in the engine; text goes via ime.c
    { 108, "show_soft_keyboard", METHOD_TYPE_VOID },
    { 109, "hide_soft_keyboard", METHOD_TYPE_VOID },
};

MethodsBoolean methodsBoolean[] = {};
MethodsByte methodsByte[] = {};
MethodsChar methodsChar[] = {};
MethodsDouble methodsDouble[] = {};
MethodsFloat methodsFloat[] = {};
MethodsInt methodsInt[] = {
    { 106, ret0_int },
    { 107, ret0_int },
};
MethodsLong methodsLong[] = {};
MethodsObject methodsObject[] = {
    { 104, dummy_obj },
    { 105, dummy_obj },
};
MethodsShort methodsShort[] = {};
MethodsVoid methodsVoid[] = {
    { 100, noop_void },
    { 101, noop_void },
    { 102, noop_void },
    { 103, noop_void },
    { 108, show_keyboard },
    { 109, hide_keyboard },
};

/*
 * JNI Fields
 */

char WINDOW_SERVICE[] = "window";
const int SDK_INT = 19;

char main_obb_mounted_path[] = DATA_PATH "main";
char patch_obb_mounted_path[] = DATA_PATH "patch";

NameToFieldID nameToFieldId[] = {
    { 0, "WINDOW_SERVICE", FIELD_TYPE_OBJECT },
    { 1, "SDK_INT", FIELD_TYPE_INT },
    { 2, "main_obb_mounted_path", FIELD_TYPE_OBJECT },
    { 3, "patch_obb_mounted_path", FIELD_TYPE_OBJECT },
    { 4, "screenWidth", FIELD_TYPE_INT },
    { 5, "screenHeight", FIELD_TYPE_INT },
    { 6, "gamepadAxisIndices", FIELD_TYPE_OBJECT },
    { 7, "gamepadAxisMinVals", FIELD_TYPE_OBJECT },
    { 8, "gamepadAxisMaxVals", FIELD_TYPE_OBJECT },
    { 9, "gamepadButtonIndices", FIELD_TYPE_OBJECT },
    { 10, "loaded_main_obb", FIELD_TYPE_BOOLEAN },
    { 11, "loaded_patch_obb", FIELD_TYPE_BOOLEAN },
    { 12, "is_licensed", FIELD_TYPE_BOOLEAN },
};

FieldsBoolean fieldsBoolean[] = {
    { 10, JNI_TRUE },
    { 11, JNI_TRUE },
    { 12, JNI_TRUE },
};
FieldsByte fieldsByte[] = {};
FieldsChar fieldsChar[] = {};
FieldsDouble fieldsDouble[] = {};
FieldsFloat fieldsFloat[] = {};
FieldsInt fieldsInt[] = {
    { 1, SDK_INT },
    { 4, 960 },
    { 5, 544 },
};
FieldsObject fieldsObject[] = {
    { 0, NULL }, // strings are JavaString objects, made in java_init_gamepad()
    { 2, NULL },
    { 3, NULL },
    { 6, NULL }, // filled by java_init_gamepad()
    { 7, NULL },
    { 8, NULL },
    { 9, NULL },
};
FieldsLong fieldsLong[] = {};
FieldsShort fieldsShort[] = {};

__FALSOJNI_IMPL_CONTAINER_SIZES

/*
 * Gamepad description, as MBNativeActivity.dumpJoystickInfo() /
 * dumpGamepadButtons() would build it for a standard Android pad.
 * Axis ids: android.view.MotionEvent.AXIS_*; key codes: KeyEvent.KEYCODE_*.
 */
static const jint axis_ids[]   = { 0, 1, 11, 14, 15, 16, 17, 18 }; // X Y Z RZ HAT_X HAT_Y LTRIGGER RTRIGGER
static const jfloat axis_min[] = { -1, -1, -1, -1, -1, -1, 0, 0 };
static const jfloat axis_max[] = {  1,  1,  1,  1,  1,  1, 1, 1 };
static const jint button_ids[] = {
    96, 97, 99, 100,   // A B X Y
    102, 103,          // L1 R1
    104, 105,          // L2 R2
    106, 107,          // THUMBL THUMBR
    108, 109,          // START SELECT
    19, 20, 21, 22,    // DPAD up down left right
};

#define N(a) (sizeof(a) / sizeof(*(a)))

static jobject make_int_array(const jint *src, jsize n) {
    JavaDynArray *jda = jda_alloc(n, FIELD_TYPE_INT);
    jint *dst = jda->array;
    for (jsize i = 0; i < n; i++) dst[i] = src[i];
    return (jobject)jda;
}

static jobject make_float_array(const jfloat *src, jsize n) {
    JavaDynArray *jda = jda_alloc(n, FIELD_TYPE_FLOAT);
    jfloat *dst = jda->array;
    for (jsize i = 0; i < n; i++) dst[i] = src[i];
    return (jobject)jda;
}

void java_init_gamepad(void) {
    for (unsigned i = 0; i < N(fieldsObject); i++) {
        switch (fieldsObject[i].id) {
            case 6: fieldsObject[i].value = make_int_array(axis_ids, N(axis_ids)); break;
            case 7: fieldsObject[i].value = make_float_array(axis_min, N(axis_min)); break;
            case 8: fieldsObject[i].value = make_float_array(axis_max, N(axis_max)); break;
            case 9: fieldsObject[i].value = make_int_array(button_ids, N(button_ids)); break;
            case 0: fieldsObject[i].value = jni->NewStringUTF(&jni, WINDOW_SERVICE); break;
            case 2: fieldsObject[i].value = jni->NewStringUTF(&jni, main_obb_mounted_path); break;
            case 3: fieldsObject[i].value = jni->NewStringUTF(&jni, patch_obb_mounted_path); break;
        }
    }
}
