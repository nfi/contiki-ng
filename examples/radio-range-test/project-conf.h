#ifndef PROJECT_CONF_H_
#define PROJECT_CONF_H_

#define NETSTACK_CONF_WITH_IPV6 0

/* Radio channel used at boot (change with 'rt channel'). */
#ifndef RANGE_TEST_CONF_CHANNEL
#define RANGE_TEST_CONF_CHANNEL 26
#endif

/* Keep the serial output to the test results. */
#define LOG_CONF_LEVEL_RADIO LOG_LEVEL_WARN

#endif /* PROJECT_CONF_H_ */
