// cm_wgroups.h — canonical warning-group ids (docs/03 §5.2).
//
// The diagnostic policy (cm_diag_engine.h) keys enable/-Werror state by a small
// integer group_id. Historically each frontend file used a private local enum;
// for -Wall/-Wextra/-Wno-<name> the DRIVER must map a flag name to the SAME id
// the emitter uses, so the stable ids live here in one shared table. group_id 0
// is reserved (always-on / ungrouped). Values are stable for golden tests.
#ifndef CM_DIAG_CM_WGROUPS_H
#define CM_DIAG_CM_WGROUPS_H

enum {
    CM_WG_NONE = 0,             // ungrouped / always-on

    // -W groups the frontend can emit. Keep contiguous and < 64.
    CM_WG_UNUSED_VARIABLE = 1,  // -Wunused-variable          (in -Wall)
    CM_WG_UNUSED_FUNCTION,      // -Wunused-function          (in -Wall)
    CM_WG_UNUSED_PARAMETER,     // -Wunused-parameter         (in -Wextra)
    CM_WG_IMPLICIT_INT,         // -Wimplicit-int             (in -Wall)
    CM_WG_IMPLICIT_FUNCTION,    // -Wimplicit-function-declaration (in -Wall)
    CM_WG_SIGN_COMPARE,         // -Wsign-compare             (in -Wextra)
    CM_WG_RETURN_TYPE,          // -Wreturn-type              (in -Wall)
    CM_WG_UNINITIALIZED,        // -Wuninitialized            (in -Wall)
    CM_WG_PARENTHESES,          // -Wparentheses              (in -Wall)
    CM_WG_SWITCH,               // -Wswitch                   (in -Wall)
    CM_WG_ATTRIBUTES,           // -Wattributes               (default on)
    CM_WG_MISSING_RETURN,       // alias of return-type missing path (in -Wall)
    CM_WG_COMPARE_DISTINCT_POINTER_TYPES, // -Wcompare-distinct-pointer-types (default on)

    CM_WG__COUNT
};

#endif // CM_DIAG_CM_WGROUPS_H
