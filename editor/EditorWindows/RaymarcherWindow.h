// RaymarcherWindow.h
#pragma once
#include "EditorWindow.h"
#include <glm/vec3.hpp>

namespace core { class Raymarcher; }

namespace editor::editorWindows {
    class RaymarcherWindow : public EditorWindow {
        using EditorWindow::EditorWindow;

        core::Raymarcher* raymarcher = nullptr;

        // the volume is always a cube, so the window edits one value per setting (read from the raymarcher in OnEnable)
        int pendingRes = 640;
        int pendingLevelCount = 4;
        float pendingLevelRatio = 2.25f;
        float pendingLevel0Size = 128.0f;
        int pendingBrickPoolDim = 72;

    public:
        void OnEnable() override;
        void OnGUI() override;
    };
}