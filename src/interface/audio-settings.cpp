/*
Studio Mixer: the Audio settings window.
Copyright (C) 2026 Glad Tidings Media. GPL-3.0-or-later, see LICENSE.
*/

#include "audio-settings.hpp"

#include "audio-interface.hpp"

#include "../asio/asio-host.hpp"
#include "../mixer-style.hpp"
#include "../console/console.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <obs-frontend-api.h>
#include <util/config-file.h>

namespace studiomixer::audio {
namespace {

constexpr const char *kSection = "StudioMixer";

QPointer<QDialog> openDialog;

class AudioSettings : public QDialog {
public:
	explicit AudioSettings(QWidget *parent) : QDialog(parent)
	{
		setAttribute(Qt::WA_DeleteOnClose);
		setWindowTitle(text("Audio.Title"));
		setMinimumWidth(560);
		auto *layout = new QVBoxLayout(this);

		/* Device: driver type, device, the driver's own settings. */
		auto *deviceBox = new QGroupBox(text("Audio.DeviceGroup"), this);
		auto *form = new QFormLayout(deviceBox);
		driver_ = new QComboBox(deviceBox);
		driver_->addItem(text("Audio.DriverShared"), static_cast<int>(Driver::Shared));
		driver_->addItem(text("Audio.DriverAsio"), static_cast<int>(Driver::Asio));
		driver_->addItem(text("Audio.DriverNone"), static_cast<int>(Driver::None));
		form->addRow(text("Audio.DriverType"), driver_);
		device_ = new QComboBox(deviceBox);
		form->addRow(text("Audio.Device"), device_);
		panel_ = new QPushButton(text("Asio.ControlPanel"), deviceBox);
		form->addRow(QString(), panel_);
		status_ = new QLabel(deviceBox);
		status_->setWordWrap(true);
		form->addRow(QString(), status_);
		/* OBS's own Mic/Aux recording the same interface: it would go out twice. */
		twice_ = new QLabel(deviceBox);
		twice_->setWordWrap(true);
		twice_->setStyleSheet(QStringLiteral("color: %1;").arg(kYellow.name()));
		muteTwice_ = new QPushButton(text("Audio.MuteTwice"), deviceBox);
		form->addRow(QString(), twice_);
		form->addRow(QString(), muteTwice_);
		connect(muteTwice_, &QPushButton::clicked, this, []() { Interface::instance()->muteAlsoInObs(); });
		layout->addWidget(deviceBox);

		/* Input config: each pair stereo, or two monos. */
		auto *inputBox = new QGroupBox(text("Audio.InputGroup"), this);
		inputs_ = new QVBoxLayout(inputBox);
		layout->addWidget(inputBox);
		auto *tracksRow = new QHBoxLayout();
		autoTracks_ = new QCheckBox(text("Audio.AutoTracks"), this);
		autoTracks_->setChecked(Interface::instance()->autoTracks());
		makeTracks_ = new QPushButton(text("Audio.MakeTracks"), this);
		tracksRow->addWidget(autoTracks_, 1);
		tracksRow->addWidget(makeTracks_);
		layout->addLayout(tracksRow);

		/* Listen: OBS's monitoring device, or the interface's outputs (ASIO). */
		auto *listenBox = new QGroupBox(text("Asio.ListenSection"), this);
		auto *listenLayout = new QVBoxLayout(listenBox);
		listen_ = new QComboBox(listenBox);
		listen_->setAccessibleName(text("Audio.ListenTo"));
		listenLayout->addWidget(listen_);
		layout->addWidget(listenBox);

		auto *buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
		connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
		layout->addWidget(buttons);

		connect(driver_, &QComboBox::activated, this, [this]() { driverPicked(); });
		connect(device_, &QComboBox::activated, this, [this]() { devicePicked(); });
		connect(panel_, &QPushButton::clicked, this, []() { asio::Host::instance()->showControlPanel(); });
		connect(autoTracks_, &QCheckBox::toggled, this, [](bool on) { Interface::instance()->setAutoTracks(on); });
		connect(makeTracks_, &QPushButton::clicked, this, []() { Interface::instance()->makeTracks(); });
		connect(listen_, &QComboBox::activated, this, [this]() {
			const int first = listen_->currentData().toInt();
			asio::Host::instance()->setListenOutput(first);
			config_set_int(obs_frontend_get_user_config(), kSection, "AsioListen", first);
			config_save_safe(obs_frontend_get_user_config(), "tmp", nullptr);
		});
		connect(Interface::instance(), &Interface::changed, this, [this]() { refresh(); });

		Interface *iface = Interface::instance();
		const int at = driver_->findData(static_cast<int>(iface->driver() == Driver::None ? Driver::Shared : iface->driver()));
		driver_->setCurrentIndex(at < 0 ? 0 : at);
		fillDevices();
		refresh();
	}

private:
	Driver pickedDriver() const { return static_cast<Driver>(driver_->currentData().toInt()); }

	void fillDevices()
	{
		const QSignalBlocker block(device_);
		device_->clear();
		const Driver d = pickedDriver();
		for (const DeviceChoice &c : Interface::choices(d))
			device_->addItem(c.inputs > 0 ? text("Audio.DeviceItem").arg(c.name).arg(c.inputs) : c.name, c.id);
		Interface *iface = Interface::instance();
		/* The picked interface, even while it isn't plugged in. */
		if (d == Driver::Shared && iface->driver() == Driver::Shared && device_->findData(iface->device()) < 0)
			device_->addItem(text("Audio.NotConnected").arg(iface->deviceName()), iface->device());
		device_->setEnabled(d != Driver::None && device_->count() > 0);
		const int at = iface->driver() == d ? device_->findData(iface->device()) : -1;
		device_->setCurrentIndex(at);
	}

	void driverPicked()
	{
		fillDevices();
		const Driver d = pickedDriver();
		if (d == Driver::None) {
			Interface::instance()->close();
			return;
		}
		/* Like a DAW: the new driver type starts on its likeliest device, the
		   one with the most inputs (shared); ASIO waits for a pick. */
		if (d == Driver::Shared && device_->count() > 0) {
			device_->setCurrentIndex(0);
			devicePicked();
		}
	}

	void devicePicked()
	{
		if (device_->currentIndex() < 0)
			return;
		Interface *iface = Interface::instance();
		if (iface->select(pickedDriver(), device_->currentData().toString()) && iface->autoTracks())
			iface->makeTracks();
	}

	void refresh()
	{
		Interface *iface = Interface::instance();
		asio::Host *host = asio::Host::instance();
		const bool asio = iface->driver() == Driver::Asio;
		panel_->setVisible(pickedDriver() == Driver::Asio);
		panel_->setEnabled(asio && host->isOpen());

		QString line;
		if (!iface->lastError().isEmpty()) {
			line = iface->lastError();
		} else if (asio && host->isOpen()) {
			line = text("Audio.StatusAsio")
				       .arg(host->inputCount())
				       .arg(host->outputCount())
				       .arg(host->sampleRate() / 1000.0, 0, 'f', 1)
				       .arg(host->bufferFrames())
				       .arg(host->bufferFrames() * 1000.0 / host->sampleRate(), 0, 'f', 1);
			/* ASIO4ALL set to the laptop's mic gives fewer inputs than the interface. */
			for (const DeviceChoice &c : Interface::choices(Driver::Shared))
				if (c.inputs > host->inputCount()) {
					line += QStringLiteral(" · ") + text("Asio.FewerInputs").arg(host->inputCount()).arg(c.name).arg(c.inputs);
					break;
				}
		} else if (iface->driver() == Driver::Shared) {
			line = iface->waiting() ? text("Audio.Waiting").arg(iface->deviceName())
						: text("Audio.StatusShared").arg(iface->inputCount());
		} else {
			line = text("Audio.StatusNone");
		}
		status_->setText(line);
		const bool warn = !iface->lastError().isEmpty() || iface->waiting();
		status_->setStyleSheet(warn ? QStringLiteral("color: %1;").arg(kYellow.name()) : QString());
		const QStringList twice = iface->alsoInObs();
		twice_->setText(text("Audio.TwiceLong").arg(twice.join(QStringLiteral(", "))));
		twice_->setVisible(!twice.isEmpty());
		muteTwice_->setVisible(!twice.isEmpty());

		/* Input config, one row per pair. */
		/* Later, not now: a pair's check box may be the one that changed this. */
		while (QLayoutItem *item = inputs_->takeAt(0)) {
			if (QWidget *w = item->widget()) {
				w->hide();
				w->deleteLater();
			}
			delete item;
		}
		const int n = iface->inputCount();
		for (int c = 0; c + 1 < n; c += 2) {
			auto *box = new QCheckBox(text("Audio.PairStereo").arg(c + 1).arg(c + 2), this);
			box->setChecked(iface->pairStereo(c / 2));
			const int pair = c / 2;
			connect(box, &QCheckBox::toggled, this, [pair](bool on) { Interface::instance()->setPairStereo(pair, on); });
			inputs_->addWidget(box);
		}
		QStringList shown;
		for (const Group &g : iface->groups())
			shown << Interface::groupText(g);
		auto *summary = new QLabel(n ? text("Audio.InputsAre").arg(shown.join(QStringLiteral(", "))) : text("Audio.NoInputs"), this);
		summary->setWordWrap(true);
		inputs_->addWidget(summary);
		makeTracks_->setEnabled(n > 0);

		/* Listen. */
		const QSignalBlocker block(listen_);
		listen_->clear();
		listen_->addItem(text("Asio.ListenObsItem"), -1);
		if (asio && host->isOpen())
			for (int c = 0; c + 1 < host->outputCount(); c += 2)
				listen_->addItem(text("Asio.ListenPair").arg(c + 1).arg(c + 2).arg(host->outputName(c)), c);
		const int at = listen_->findData(host->listenOutput());
		listen_->setCurrentIndex(at < 0 ? 0 : at);
		listen_->setEnabled(listen_->count() > 1);
	}

	QComboBox *driver_;
	QComboBox *device_;
	QPushButton *panel_;
	QLabel *status_;
	QLabel *twice_;
	QPushButton *muteTwice_;
	QVBoxLayout *inputs_;
	QCheckBox *autoTracks_;
	QPushButton *makeTracks_;
	QComboBox *listen_;
};

} // namespace

void showAudioSettings(QWidget *parent)
{
	if (openDialog) {
		openDialog->raise();
		openDialog->activateWindow();
		return;
	}
	auto *dialog = new AudioSettings(parent);
	openDialog = dialog;
	dialog->show();
}

} // namespace studiomixer::audio
