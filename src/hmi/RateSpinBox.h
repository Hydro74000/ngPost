// Copyright (C) 2026 Hydro74000 <acymap@gmail.com>
//========================================================================
//
// A rate that follows another one until it is changed: -1 stands for "the
// general one" and shows its value, from which the arrows start.
//
//========================================================================

#ifndef HMI_RATESPINBOX_H
#define HMI_RATESPINBOX_H

#include <QSpinBox>

class RateSpinBox : public QSpinBox
{
public:
    explicit RateSpinBox(QWidget *parent = nullptr)
        : QSpinBox(parent)
    {
        setRange(-1, 100);
        setSuffix(QStringLiteral(" %"));
    }

    void setGeneral(int rate)
    {
        _general = rate;
        setSpecialValueText(QString::number(rate) + suffix());
    }
    //! The rate that applies.
    int rate() const { return value() < 0 ? _general : value(); }

    void stepBy(int steps) override
    {
        if (value() < 0)
            setValue(qBound(0, _general + steps, maximum()));
        else
            setValue(qBound(0, value() + steps, maximum()));
    }

protected:
    StepEnabled stepEnabled() const override
    {
        StepEnabled steps = StepNone;
        if (isReadOnly())
            return steps;
        if (rate() > 0)
            steps |= StepDownEnabled;
        if (rate() < maximum())
            steps |= StepUpEnabled;
        return steps;
    }

private:
    int _general = 0;
};

#endif // HMI_RATESPINBOX_H
