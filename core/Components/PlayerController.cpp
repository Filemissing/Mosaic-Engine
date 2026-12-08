//
// Created by micha on 19/10/2025.
//

#include "PlayerController.h"
#include <glm/vec2.hpp>

#include "../GameObject.h"
#include "imgui.h"
#include "../../editor/Editor.h"


namespace core {
    bool PlayerController::inputLocked = false;

    void PlayerController::Update() {
        if (inputLocked) return;

        GLFWwindow* window = editor::Editor::mainWindow;
        glm::vec2 deltaMouse = editor::Editor::deltaMouse;
        float deltaTime = editor::Editor::deltaTime;

        if (glfwGetMouseButton(window, GLFW_MOUSE_BUTTON_RIGHT) == GLFW_PRESS && editor::Editor::viewPort->isHovered) {
            glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_DISABLED);

            if (isMoving) {
                gameObject->transform.Rotate(glm::vec3(1, 0, 0), -deltaMouse.y * rotateSpeed);
                gameObject->transform.Rotate(glm::vec3(0, 1, 0), -deltaMouse.x * rotateSpeed);

                glm::vec3 movement(0.0f, 0.0f, 0.0f);
                float speed = moveSpeed;
                if (glfwGetKey(window, GLFW_KEY_W) == GLFW_PRESS) movement += -gameObject->transform.forward;
                if (glfwGetKey(window, GLFW_KEY_S) == GLFW_PRESS) movement += gameObject->transform.forward;
                if (glfwGetKey(window, GLFW_KEY_A) == GLFW_PRESS) movement += -gameObject->transform.right;
                if (glfwGetKey(window, GLFW_KEY_D) == GLFW_PRESS) movement += gameObject->transform.right;
                if (glfwGetKey(window, GLFW_KEY_Q) == GLFW_PRESS) movement += -gameObject->transform.up;
                if (glfwGetKey(window, GLFW_KEY_E) == GLFW_PRESS) movement += gameObject->transform.up;

                if (glfwGetKey(window, GLFW_KEY_LEFT_SHIFT) == GLFW_PRESS) speed *= 2.0f;

                gameObject->transform.Translate(movement * speed * deltaTime);
            }
            else {
                isMoving = true;
                double x, y; glfwGetCursorPos(window, &x, &y);
                editor::Editor::oldMousePos = glm::vec2(x, y); // the mode switch moved the cursor; don't count that as movement
            }
        }
        else {
            glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_NORMAL);
            isMoving = false;
        }
    }

    void PlayerController::OnInspectorGUI() {
        ImGui::InputFloat("Movement Speed", &moveSpeed);
        ImGui::InputFloat("Rotation Speed", &rotateSpeed);
    }

    nlohmann::json PlayerController::Serialize() {
        nlohmann::json json;
        json["type"] = "PlayerController";
        json["moveSpeed"] = moveSpeed;
        json["rotateSpeed"] = rotateSpeed;
        return json;
    }
    void PlayerController::Deserialize(const nlohmann::json& json) {
        moveSpeed = json["moveSpeed"];
        rotateSpeed = json["rotateSpeed"];
    }
}
