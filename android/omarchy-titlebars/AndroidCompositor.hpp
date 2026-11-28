#pragma once

#include "../../src/helpers/AnimatedVariable.hpp"

class CDecorationPositioner;
class CInputManager;
class CSeatManager;

namespace Layout {
    class CLayoutManager;
}
namespace Render {
    class IHyprRenderer;
}
namespace Render::GL {
    class CHyprOpenGLImpl;
}

// Bionic can give a dynamically loaded plugin its own copy of inline C++
// globals. Resolve these objects explicitly in the compositor's shared library.
namespace OmarchyTitlebars {
    CDecorationPositioner* decorationPositioner();
    CInputManager* inputManager();
    CSeatManager* seatManager();
    Layout::CLayoutManager* layoutManager();
    Render::IHyprRenderer* renderer();
    Render::GL::CHyprOpenGLImpl* openGL();
    PHLANIMVAR<CHyprColor> createBarColorAnimation(const CHyprColor& color, const PHLWINDOW& window);
}
