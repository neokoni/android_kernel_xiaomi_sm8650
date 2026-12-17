#ifndef _LINUX_INPUT_PM8941_PWRKEY_H
#define _LINUX_INPUT_PM8941_PWRKEY_H

struct notifier_block;

int pm8941_pwrkey_register_bark_notifier(struct notifier_block *nb);
int pm8941_pwrkey_unregister_bark_notifier(struct notifier_block *nb);

#endif
