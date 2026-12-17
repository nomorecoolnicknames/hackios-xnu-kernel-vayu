/*
 * The sensors' QMI service (SSC, service 0x190) on the sensors DSP of the POCO X3 Pro
 * (vayu, SM8150-AC): bsd/dev/vayu_ssc.c. The service lives on the SLPI; vayu_slpi.c
 * brings the SLPI up and this is what talks to SSC once its GLINK channel is open.
 */
#ifndef _SYS_VAYU_SSC_H_
#define _SYS_VAYU_SSC_H_

#include <stdbool.h>
#include <stdint.h>

struct hakios_qrtr_ops;

/*
 * Talk to SSC at (node, port) through the router `ops' (vayu_pas.c's vayu_qrtr_ops, attached to
 * the SLPI's IPCRTR channel): level 4 = SUID lookups + attributes; level 5 = also stream accel
 * (then gyro) for `secs' seconds each, then disable; level 6 = keep accelerometer, ambient-light
 * and proximity streams on until the run ends. One port of ours is opened for the run and closed
 * before returning. True when at least one SUID answer came back.
 *
 * With boot-arg vayu_sensors_real=1 (default 0) a level below 6 is raised to 6 and level 6 keeps
 * every sensor the registry named (accelerometer, gyroscope, magnetometer, ambient light,
 * proximity) streaming, mounted and, for the accelerometer, drained through the step counter and
 * the orientation filter below.
 */
bool vayu_ssc_run(const struct hakios_qrtr_ops *ops, uint32_t node, uint32_t port, uint32_t level, uint32_t secs);

/* Level 6's endless stream ends (vayu_slpi_quiesce, at the run's end and on a panic). */
void vayu_ssc_quiesce(void);

/*
 * What a read of /dev/vayu-motion gives (level 6): the latest accelerometer, ambient-light and
 * proximity samples as SSC reports them. The first four members are v1 (accelerometer only) and
 * stay where they were; v2 appends the light and proximity ones, v3 the gyroscope, the
 * magnetometer, the step counter and the orientation. seq counts samples; 0: none yet.
 * accel_mm_s2 is in mm/s^2, x y z in the sensor's frame (no mount matrix applied); the v3
 * accel_board_mm_s2 is the same sample with the DSP's mount matrix applied (equal to accel_mm_s2
 * when the DSP published no usable matrix, or with vayu_sensors_real=0). lux_milli is lux in
 * thousandths. prox_near is 1 near, 0 far, -1 unknown. gyro_milli is the DSP's rate unit as it
 * reports it (the sensor core does not say whether that is rad/s or m/s), mag_ut is microtesla.
 * A reader asking for at least the v1 prefix gets it. The same samples are on the per-sensor
 * nodes below too, for a reader that wants only one of them.
 */
#define VAYU_MOTION_VERSION     3
struct vayu_motion {
	uint32_t version;
	uint32_t seq;
	int32_t  accel_mm_s2[3];
	uint32_t age_ms;
	uint32_t light_seq;
	int32_t  lux_milli;
	uint32_t light_age_ms;
	uint32_t prox_seq;
	int32_t  prox_near;
	int32_t  prox_distance;
	uint32_t prox_age_ms;
	/* v3 */
	int32_t  accel_board_mm_s2[3];
	uint32_t gyro_seq;
	int32_t  gyro_milli[3];
	uint32_t gyro_age_ms;
	uint32_t mag_seq;
	int32_t  mag_ut[3];
	uint32_t mag_age_ms;
	uint32_t step_seq;
	uint32_t steps;
	uint32_t step_cadence_spm;
	uint32_t step_distance_mm;
	uint32_t step_age_ms;
	uint32_t orientation;           /* VAYU_ORIENT_* below */
	int32_t  off_axis_permille;     /* how far past the other axis the winner is, thousandths */
	uint32_t orientation_seq;
};

/*
 * /dev/vayu-als and /dev/vayu-prox: the same ambient-light and proximity samples on devices of
 * their own, so that the HID shims in userland can read one without knowing struct vayu_motion
 * (and without caring when the accelerometer's sample changes). seq is the number of changes
 * this sensor has produced; 0 means none yet, and the rest is then zero (near: -1, unknown).
 * lux_milli is lux in thousandths; prox_near is 1 near, 0 far; prox_distance is the sensor
 * core's own distance figure. age_ms is how old the sample was when the reader read it.
 */
#define VAYU_ALS_VERSION        1
struct vayu_als {
	uint32_t version;
	uint32_t seq;
	int32_t  lux_milli;
	uint32_t age_ms;
};

#define VAYU_PROX_VERSION       1
struct vayu_prox {
	uint32_t version;
	uint32_t seq;
	int32_t  near;
	int32_t  distance;
	uint32_t age_ms;
};

/*
 * The per-sensor level-6 nodes vayu_sensors_real=1 makes besides those two: the gyroscope, the
 * magnetometer, the step counter and the orientation the kernel works out of the accelerometer.
 * One small struct each, never blocking, seq 0 until the first sample (or, for the step counter
 * and the orientation, until the first change).
 */
#define VAYU_GYRO_VERSION       1
struct vayu_gyro {
	uint32_t version;
	uint32_t seq;
	int32_t  gyro_milli[3];         /* the DSP's rate unit, as it reports it */
	uint32_t age_ms;
};

#define VAYU_MAG_VERSION        1
struct vayu_mag {
	uint32_t version;
	uint32_t seq;
	int32_t  mag_ut[3];             /* microtesla */
	uint32_t age_ms;
};

#define VAYU_STEP_VERSION       1
struct vayu_step {
	uint32_t version;
	uint32_t seq;                   /* changes of the count */
	uint32_t steps;                 /* since the run began */
	uint32_t cadence_spm;           /* steps a minute, from the last interval */
	uint32_t distance_mm;           /* the stride estimate below, accumulated */
	uint32_t age_ms;                /* since the last step */
};

#define VAYU_ORIENT_VERSION     1
struct vayu_orient {
	uint32_t version;
	uint32_t seq;                   /* changes of the orientation */
	uint32_t orientation;           /* VAYU_ORIENT_* */
	int32_t  off_axis_permille;     /* how far past the other axis the winner is, thousandths */
	uint32_t age_ms;
};

/* UIDeviceOrientation's values: what a userland shim hands to backboardd's orientation manager. */
#define VAYU_ORIENT_UNKNOWN             0
#define VAYU_ORIENT_PORTRAIT            1
#define VAYU_ORIENT_PORTRAIT_UPSIDE_DOWN 2
#define VAYU_ORIENT_LANDSCAPE_LEFT      3
#define VAYU_ORIENT_LANDSCAPE_RIGHT     4
#define VAYU_ORIENT_FACE_UP            5
#define VAYU_ORIENT_FACE_DOWN          6

/* The last accelerometer sample in mm/s^2 (x, y, z as SSC reports them) and its age; false if none yet. */
bool vayu_ssc_accel(int32_t mm_s2[3], uint64_t *age_ns);

/*
 * The last ambient-light sample in thousandths of a lux and its age; false if none yet. Valid only
 * once an SSC run has streamed the light. bsd/dev/vayu_wled.c's auto-brightness follows it.
 */
bool vayu_ssc_light(int32_t *lux_milli, uint64_t *age_ns);

/* The last proximity sample: 1 near, 0 far; false if none yet. */
bool vayu_ssc_prox(int32_t *near, uint32_t *distance, uint64_t *age_ns);

/*
 * The last accelerometer sample with the DSP's mount matrix applied, in mm/s^2, and its age. What
 * a reader of the board's own axes (a HID shim's autorotation) wants; false if none yet.
 */
bool vayu_ssc_accel_board(int32_t mm_s2[3], uint64_t *age_ns);

/* The last gyroscope sample in the DSP's unit and its age; false if none yet. */
bool vayu_ssc_gyro(int32_t gyro_milli[3], uint64_t *age_ns);

/* The last magnetometer sample in microtesla and its age; false if none yet. */
bool vayu_ssc_mag(int32_t mag_ut[3], uint64_t *age_ns);

/* The step counter and the orientation the kernel derives from the accelerometer. */
bool vayu_ssc_steps(uint32_t *steps, uint32_t *cadence_spm, uint32_t *distance_mm, uint64_t *age_ns);
bool vayu_ssc_orientation(uint32_t *orientation, int32_t *off_axis_permille, uint64_t *age_ns);

#endif /* _SYS_VAYU_SSC_H_ */
