/*
Studio Mixer: a VST 3 plug-in's own window (IPlugView) inside a Qt tool
window. The plug-in draws into a native child widget's HWND; sizes go both
ways: the plug-in asks with IPlugFrame::resizeView, the user drags the
window when the view can resize (checkSizeConstraint, then onSize). The
view works in physical pixels, Qt in logical ones: scale_ converts, and the
view is told the scale (IPlugViewContentScaleSupport).
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#pragma once

#include <QWidget>

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/gui/iplugview.h"
#include "pluginterfaces/gui/iplugviewcontentscalesupport.h"
#include "pluginterfaces/vst/ivsteditcontroller.h"

namespace studiomixer::console {

class Vst3Editor : public QWidget {
public:
	Vst3Editor(Steinberg::Vst::IEditController *controller, const QString &title, QWidget *parent);
	~Vst3Editor() override;

	/* False when the plug-in has no window of its own (or none for Windows). */
	bool ok() const { return view_ != nullptr; }
	/* IPlugFrame::resizeView. */
	bool resizeFromPlugin(Steinberg::ViewRect *rect);

protected:
	void resizeEvent(QResizeEvent *event) override;

private:
	class Frame;
	void setScale(double scale);
	QSize logical(const Steinberg::ViewRect &rect) const;

	Steinberg::IPtr<Steinberg::IPlugView> view_;
	Steinberg::IPtr<Frame> frame_;
	QWidget *host_ = nullptr;
	bool canResize_ = false;
	bool resizing_ = false;
	double scale_ = 1.0;
};

} // namespace studiomixer::console
