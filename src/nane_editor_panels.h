#pragma once
#include "nane_services.h"

// Publish one NaneService per contribution. The suffix uniquely identifies
// the provider and contribution. Text is UTF-8. All callbacks are synchronous,
// run on the editor thread, and must not throw or retain the borrowed UI.
#define NANE_EDITOR_PANEL_PREFIX "nane.editor.panel."
#define NANE_EDITOR_PANEL_VERSION 1u

typedef struct NaneEditorUiV1 {
    const char* panel;
    const char* tab; // null for a panel's main area
    void (*heading)(const char* label);
    void (*text)(const char* text);
    void (*help)(const char* text);
    int (*toggle)(const char* label, int* value);
    int (*real)(const char* label, float* value, float step, float minimum, float maximum);
    int (*integer)(const char* label, int* value, float step, int minimum, int maximum);
    int (*choice)(const char* label, int* index, const char* const* items, int count);
    int (*input)(const char* label, char* utf8, uint32_t capacity);
    int (*button)(const char* label);
    // True on release after editing the last drag/input widget.
    int (*committed)(void);
} NaneEditorUiV1;

typedef struct NaneEditorPanelV1 {
    const char* panel; // exact window name, e.g. "Renderer"
    const char* tab;   // optional nested tab name, e.g. "Physics" in "Inspector"
    void* context;
    void (*draw)(void* context, const NaneEditorUiV1* ui);
} NaneEditorPanelV1;

// Optional game-module contribution. Same service tables as NanePluginV2.
// Return null past the last service. Tables are borrowed for this UI frame.
#define NANE_EDITOR_SERVICE_SYMBOL "nane_editor_service_v1"
typedef const NaneService* (*NaneEditorServiceAtV1)(uint64_t instance, int preview, uint32_t index);
