// SPDX-License-Identifier: GPL-2.0-only
/* Per-open CPU frequency votes for the A1260 Power HAL. No raw clock writes. */
#include <linux/cpufreq.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pm_qos.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

/* ABI: one complete native/little-endian ARM32 write, three unsigned words.
 * Zero min/max removes that bound. Nonzero min requires 1..10000 ms expiry.
 * Max votes live until the next write or last close; neither vote holds wake.
 */
struct mt6580_perf_vote {
	__u32 min_khz;
	__u32 max_khz;
	__u32 duration_ms;
};

struct mt6580_perf {
	struct cpufreq_policy *policy;
	struct freq_qos_request min_req;
	struct freq_qos_request max_req;
	struct delayed_work expiry;
	struct mutex lock;
	u32 minimum;
	u32 maximum;
	u64 deadline_ns;
	u64 updates;
};

static void mt6580_perf_expire(struct work_struct *work)
{
	struct mt6580_perf *perf = container_of(to_delayed_work(work),
					      struct mt6580_perf, expiry);
	u64 now;

	mutex_lock(&perf->lock);
	now = ktime_get_boottime_ns();
	if (perf->minimum && now < perf->deadline_ns) {
		/* A concurrent newer write can move the deadline past this work. */
		mod_delayed_work(system_wq, &perf->expiry,
				nsecs_to_jiffies(perf->deadline_ns - now) + 1);
	} else {
		freq_qos_update_request(&perf->min_req, FREQ_QOS_MIN_DEFAULT_VALUE);
		perf->minimum = 0;
		perf->deadline_ns = 0;
	}
	mutex_unlock(&perf->lock);
}

static int mt6580_perf_open(struct inode *inode, struct file *file)
{
	struct mt6580_perf *perf;
	int ret;

	perf = kzalloc(sizeof(*perf), GFP_KERNEL);
	if (!perf)
		return -ENOMEM;
	perf->policy = cpufreq_cpu_get(0);
	if (!perf->policy) {
		ret = -ENODEV;
		goto free;
	}
	mutex_init(&perf->lock);
	INIT_DELAYED_WORK(&perf->expiry, mt6580_perf_expire);
	ret = freq_qos_add_request(&perf->policy->constraints, &perf->min_req,
				   FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE);
	if (ret < 0)
		goto put;
	ret = freq_qos_add_request(&perf->policy->constraints, &perf->max_req,
				   FREQ_QOS_MAX, FREQ_QOS_MAX_DEFAULT_VALUE);
	if (ret < 0)
		goto remove_min;
	file->private_data = perf;
	return 0;

remove_min:
	freq_qos_remove_request(&perf->min_req);
put:
	cpufreq_cpu_put(perf->policy);
free:
	kfree(perf);
	return ret;
}

static ssize_t mt6580_perf_write(struct file *file, const char __user *buffer,
				 size_t count, loff_t *position)
{
	struct mt6580_perf *perf = file->private_data;
	struct mt6580_perf_vote vote;
	u32 low = perf->policy->cpuinfo.min_freq;
	u32 high = perf->policy->cpuinfo.max_freq;
	int ret;

	if (count != sizeof(vote))
		return -EINVAL;
	if (copy_from_user(&vote, buffer, sizeof(vote)))
		return -EFAULT;
	if ((vote.min_khz && (vote.min_khz < low || vote.min_khz > high)) ||
	    (vote.max_khz && (vote.max_khz < low || vote.max_khz > high)) ||
	    (vote.max_khz && vote.min_khz > vote.max_khz) ||
	    (vote.min_khz && (!vote.duration_ms || vote.duration_ms > 10000)) ||
	    (!vote.min_khz && vote.duration_ms))
		return -EINVAL;

	mutex_lock(&perf->lock);
	ret = freq_qos_update_request(&perf->max_req, vote.max_khz ?
			vote.max_khz : FREQ_QOS_MAX_DEFAULT_VALUE);
	if (ret < 0)
		goto unlock;
	ret = freq_qos_update_request(&perf->min_req, vote.min_khz ?
			vote.min_khz : FREQ_QOS_MIN_DEFAULT_VALUE);
	if (ret < 0) {
		freq_qos_update_request(&perf->max_req, perf->maximum ?
				perf->maximum : FREQ_QOS_MAX_DEFAULT_VALUE);
		goto unlock;
	}
	perf->minimum = vote.min_khz;
	perf->maximum = vote.max_khz;
	perf->updates++;
	perf->deadline_ns = vote.min_khz ? ktime_get_boottime_ns() +
			(u64)vote.duration_ms * NSEC_PER_MSEC : 0;
	if (vote.min_khz)
		mod_delayed_work(system_wq, &perf->expiry,
				msecs_to_jiffies(vote.duration_ms));
	else
		cancel_delayed_work(&perf->expiry);
	ret = count;
unlock:
	mutex_unlock(&perf->lock);
	return ret;
}

static ssize_t mt6580_perf_read(struct file *file, char __user *buffer,
				size_t count, loff_t *position)
{
	struct mt6580_perf *perf = file->private_data;
	char text[192];
	u64 now, remaining;
	int length;

	mutex_lock(&perf->lock);
	now = ktime_get_boottime_ns();
	remaining = perf->deadline_ns > now ? perf->deadline_ns - now : 0;
	length = scnprintf(text, sizeof(text),
		"min_khz=%u max_khz=%u remaining_ms=%llu updates=%llu effective_min=%d effective_max=%d\n",
		perf->minimum, perf->maximum, div_u64(remaining, NSEC_PER_MSEC),
		perf->updates,
		freq_qos_read_value(&perf->policy->constraints, FREQ_QOS_MIN),
		freq_qos_read_value(&perf->policy->constraints, FREQ_QOS_MAX));
	mutex_unlock(&perf->lock);
	return simple_read_from_buffer(buffer, count, position, text, length);
}

static int mt6580_perf_release(struct inode *inode, struct file *file)
{
	struct mt6580_perf *perf = file->private_data;

	cancel_delayed_work_sync(&perf->expiry);
	freq_qos_remove_request(&perf->min_req);
	freq_qos_remove_request(&perf->max_req);
	cpufreq_cpu_put(perf->policy);
	kfree(perf);
	return 0;
}

static const struct file_operations mt6580_perf_fops = {
	.owner = THIS_MODULE,
	.open = mt6580_perf_open,
	.read = mt6580_perf_read,
	.write = mt6580_perf_write,
	.release = mt6580_perf_release,
	.llseek = default_llseek,
};

static struct miscdevice mt6580_perf_device = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mt6580-perf",
	.fops = &mt6580_perf_fops,
	.mode = 0600,
};

static int __init mt6580_perf_init(void)
{
	if (!of_machine_is_compatible("wingtech,wt6580-we-n"))
		return -ENODEV;
	return misc_register(&mt6580_perf_device);
}
module_init(mt6580_perf_init);

static void __exit mt6580_perf_exit(void)
{
	misc_deregister(&mt6580_perf_device);
}
module_exit(mt6580_perf_exit);

MODULE_DESCRIPTION("A1260 per-file CPU frequency QoS votes");
MODULE_LICENSE("GPL");
