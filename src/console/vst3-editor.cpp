/*
Studio Mixer: a VST 3 plug-in's own window.
Copyright (C) 2026 Glad Tidings Media. GPL-2.0-or-later, see LICENSE.
*/

#include "vst3-editor.hpp"

#include "pluginterfaces/base/funknownimpl.h"

#include <QGuiApplication>
#include <QResizeEvent>
#include <QScreen>
#include <QWindow>

#include <algorithm>
#include <cmath>

using namespace Steinberg;

namespace studiomixer::console {

/* Reference counted: a plug-in may let go of it after the window is gone
   (some release it only when their view dies, with their controller), so
   it outlives the editor and just stops forwarding. */
class Vst3Editor::Frame : public U::Implements<U::Directly<IPlugFrame>> {
public:
	explicit Frame(Vst3Editor *editor) : editor_(editor) {}
	void detach() { editor_ = nullptr; }
	tresult PLUGIN_API resizeView(IPlugView *, ViewRect *rect) override
	{
		return editor_ && rect && editor_->resizeFromPlugin(rect) ? kResultTrue : kResultFalse;
	}

private:
	Vst3Editor *editor_;
};

Vst3Editor::Vst3Editor(Vst::IEditController *controller, const QString &title, QWidget *parent)
	: QWidget(parent, Qt::Tool | Qt::WindowTitleHint | Qt::WindowCloseButtonHint)
{
	setObjectName("studioMixerPluginWindow");
	setAttribute(Qt::WA_DeleteOnClose, true);
	setWindowTitle(title);
	if (!controller)
		return;
	IPlugView *view = controller->createView(Vst::ViewType::kEditor);
	if (!view)
		return;
	view_ = owned(view);
	if (view_->isPlatformTypeSupported(kPlatformTypeHWND) != kResultTrue) {
		view_ = nullptr;
		return;
	}

	/* The plug-in's HWND goes inside this one; it paints all of it. */
	host_ = new QWidget(this);
	host_->setAttribute(Qt::WA_NativeWindow, true);
	host_->setAttribute(Qt::WA_NoSystemBackground, true);
	host_->setAttribute(Qt::WA_OpaquePaintEvent, true);

	QScreen *screen = parent ? parent->screen() : QGuiApplication::primaryScreen();
	scale_ = screen ? screen->devicePixelRatio() : 1.0;
	if (auto support = U::cast<IPlugViewContentScaleSupport>(view_))
		support->setContentScaleFactor(static_cast<IPlugViewContentScaleSupport::ScaleFactor>(scale_));
	frame_ = owned(new Frame(this));
	view_->setFrame(frame_);
	canResize_ = view_->canResize() == kResultTrue;

	ViewRect rect{};
	view_->getSize(&rect);
	const QSize size = logical(rect);
	resizing_ = true;
	if (canResize_)
		resize(size);
	else
		setFixedSize(size);
	host_->setGeometry(0, 0, size.width(), size.height());
	resizing_ = false;

	const WId id = host_->winId();
	if (view_->attached(reinterpret_cast<void *>(id), kPlatformTypeHWND) != kResultTrue) {
		view_->setFrame(nullptr);
		view_ = nullptr;
		return;
	}
	if (QWindow *window = windowHandle())
		connect(window, &QWindow::screenChanged, this, [this](QScreen *s) {
			if (s)
				setScale(s->devicePixelRatio());
		});
}

Vst3Editor::~Vst3Editor()
{
	/* Before Qt destroys the HWND the plug-in drew into. */
	if (view_) {
		view_->setFrame(nullptr);
		view_->removed();
		view_ = nullptr;
	}
	if (frame_)
		frame_->detach();
}

QSize Vst3Editor::logical(const ViewRect &rect) const
{
	return {std::max(1, static_cast<int>(std::lround(rect.getWidth() / scale_))),
		std::max(1, static_cast<int>(std::lround(rect.getHeight() / scale_)))};
}

void Vst3Editor::setScale(double scale)
{
	if (!view_ || std::abs(scale - scale_) < 1e-3)
		return;
	scale_ = scale;
	if (auto support = U::cast<IPlugViewContentScaleSupport>(view_))
		support->setContentScaleFactor(static_cast<IPlugViewContentScaleSupport::ScaleFactor>(scale_));
	/* A plug-in that scales asks for its new size itself; one that doesn't
	   keeps its pixels, which are fewer logical ones now. */
	ViewRect rect{};
	view_->getSize(&rect);
	const QSize size = logical(rect);
	resizing_ = true;
	if (canResize_)
		resize(size);
	else
		setFixedSize(size);
	resizing_ = false;
}

bool Vst3Editor::resizeFromPlugin(ViewRect *rect)
{
	if (!view_ || !host_)
		return false;
	const QSize size = logical(*rect);
	resizing_ = true;
	if (canResize_)
		resize(size);
	else
		setFixedSize(size);
	host_->setGeometry(0, 0, size.width(), size.height());
	resizing_ = false;
	ViewRect current{};
	view_->getSize(&current);
	if (current.getWidth() != rect->getWidth() || current.getHeight() != rect->getHeight())
		view_->onSize(rect);
	return true;
}

void Vst3Editor::resizeEvent(QResizeEvent *event)
{
	QWidget::resizeEvent(event);
	if (!host_)
		return;
	host_->setGeometry(rect());
	if (resizing_ || !view_ || !canResize_)
		return;
	/* The user dragged the window: the plug-in may round the size to one it
	   supports. */
	ViewRect want(0, 0, static_cast<int32>(std::lround(width() * scale_)),
		      static_cast<int32>(std::lround(height() * scale_)));
	const ViewRect asked = want;
	if (view_->checkSizeConstraint(&want) == kResultTrue &&
	    (want.getWidth() != asked.getWidth() || want.getHeight() != asked.getHeight())) {
		const QSize size = logical(want);
		resizing_ = true;
		resize(size);
		host_->setGeometry(0, 0, size.width(), size.height());
		resizing_ = false;
	}
	view_->onSize(&want);
}

} // namespace studiomixer::console
