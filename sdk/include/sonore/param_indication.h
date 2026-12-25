// SPDX-License-Identifier: Apache-2.0
//
// What a host says about a parameter for the editor to show on its control: a
// hardware knob mapped to it, or its automation. CLAP's param-indication.
#pragma once

#include <cstdint>
#include <string>

namespace sonore {

/**
 * One parameter's marks, as the host last set them. None is saved, and none is
 * set until a host says so; outside CLAP no host does.
 *
 * A colour is 0xAARRGGBB, and 0 where the host left the choice to the plugin.
 */
struct ParamIndication {
  /** What the host's automation of the parameter is doing. */
  enum class Automation {
    None,       ///< there is none
    Present,    ///< there is some, not playing
    Playing,    ///< it is moving the parameter
    Recording,  ///< the parameter's moves are being written
    Overriding  ///< the user moved the control, and it waits
  };

  /** A hardware control moves this parameter. */
  bool mapped = false;
  /** The mapping's colour, or 0. */
  uint32_t mappingColour = 0;
  /** A few characters for the hardware control, "K1" say, or empty. */
  std::string label;
  /** The mapping in words, for a tooltip, or empty. */
  std::string description;
  /** What the automation is doing. */
  Automation automation = Automation::None;
  /** The automation's colour, or 0. */
  uint32_t automationColour = 0;

  /** The one colour a control with room for one mark shows: automation under
   *  way before a mapping, a mapping before automation at rest, and a colour of
   *  this SDK's where the host gave none. 0 for no mark. */
  uint32_t colour() const {
    const bool moving = automation != Automation::None && automation != Automation::Present;
    if (mapped && !moving) return mappingColour ? mappingColour : 0xFF4DA3FFu;
    if (automation == Automation::None) return 0;
    if (automationColour) return automationColour;
    switch (automation) {
      case Automation::Playing: return 0xFF3FBF6Fu;
      case Automation::Recording: return 0xFFE5484Du;
      case Automation::Overriding: return 0xFFF0A030u;
      default: return 0xFF8A93A0u;
    }
  }
};

} // namespace sonore
