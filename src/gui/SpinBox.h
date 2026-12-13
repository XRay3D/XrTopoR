#pragma once
// The numeric fields of the application: a step of 0.01, of 0.1 with Ctrl held — by the wheel, the arrow keys
// and the arrow buttons alike (Qt's own Ctrl multiplier, the wheel and the keys only, is replaced by this one).
#include <QDoubleSpinBox>
#include <optional>

#include "gui/Units.h"

namespace xr::gui {

class DoubleSpinBox : public QDoubleSpinBox {
 public:
  static constexpr double kStep = 0.01;
  explicit DoubleSpinBox(QWidget* parent = nullptr);
  void stepBy(int steps) override;

 protected:
  void wheelEvent(QWheelEvent* e) override;
  void keyPressEvent(QKeyEvent* e) override;

 private:
  std::optional<bool> ctrl_;  // Ctrl of the event being handled; else the keyboard's
};

// A field of a length in the design's unit, alike in every dialog: 4 decimals in mm, 3 in mils (0.1 µm, 0.025 µm),
// between `loNm` and `hiNm`; the unit after the number unless the field is a cell under a header that names it.
DoubleSpinBox* lengthSpin(Unit u, double loNm, double hiNm, bool suffix = true);

}  // namespace xr::gui
