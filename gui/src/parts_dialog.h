/*
 * parts_dialog.h -- the parts on a running board's I2C and SPI buses and its
 * 1-Wire lines (project.md section 5.0): each part listed, a display's
 * picture as it is now, and a sensor's measures, each set to what the world
 * it measures should be, as `hull exec ID -- i2c NAME WHAT VALUE` sets it, or
 * `spi` or `onewire`. Read through `hull exec ID -- i2c`, `i2c NAME` and `i2c
 * NAME picture`, once a second while open.
 */

#ifndef HULL_GUI_PARTS_DIALOG_H
#define HULL_GUI_PARTS_DIALOG_H

#include <QDialog>
#include <QStringList>

class QDoubleSpinBox;
class QFormLayout;
class QLabel;
class QPushButton;
class QTimer;
class QTreeWidget;

class parts_dialog : public QDialog {
	Q_OBJECT

public:
	parts_dialog(const QString &hull_program, const QString &machine, QWidget *parent = nullptr);

private:
	void reload_parts();
	void reload_chosen();
	bool set_measure(const QString &what, double value);
	bool ask(const QString &bus, const QStringList &words, QString *out, QString *error);

	QString      hull;
	QString      id;
	QTreeWidget *parts;
	QLabel      *picture;
	QFormLayout *measures;
	QWidget     *measures_box;
	QLabel      *said;
	QPushButton *plug;   /* a card taken out of its socket, and put in */
	QTimer      *poll;
	QString      shown;  /* the part the measures were laid out for */
	QStringList  measured;  /* their names, in order */
};

#endif
