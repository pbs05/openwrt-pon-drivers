// SPDX-License-Identifier: GPL-2.0-only

#include <airoha-pon-frontend.h>
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/workqueue.h>

#include "airoha-xpon-private.h"
#include "airoha-xpon-omci.h"
#include "airoha-xpon-xgpon.h"

static bool xgpon_stock_bwmap;
module_param(xgpon_stock_bwmap, bool, 0444);
MODULE_PARM_DESC(
	xgpon_stock_bwmap,
	"Use AN7583 XG-PON BWmap grant filters");

static void airoha_xpon_xgpon_release_mac_interfaces(struct airoha_xpon *xpon)
{
	/* Clear MBI/MPI stop bits after SW_RST is released. */
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_MBI_MPI_STOP,
	                         AIROHA_XGPON_MBI_MPI_STOP_MASK, 0);
}

static void airoha_xpon_xgpon_stop_mac_interfaces(struct airoha_xpon *xpon,
                                                  const char *reason)
{
	u32 value;
	int ret;

	/* All four done bits mark a quiescent MAC before reset. */
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_MBI_MPI_STOP,
	                         AIROHA_XGPON_MBI_MPI_STOP_MASK,
	                         AIROHA_XGPON_MBI_MPI_STOP_MASK);
	ret = readl_poll_timeout_atomic(
		xpon->xgpon_base + AIROHA_XGPON_MBI_MPI_STOP, value,
		(value & AIROHA_XGPON_MBI_MPI_STOP_DONE_MASK) ==
			AIROHA_XGPON_MBI_MPI_STOP_DONE_MASK,
		1, 3000);
	if (ret) {
		xpon->stats.mbi_stop_timeout_count++;
		WRITE_ONCE(xpon->stats.last_mbi_stop_timeout_raw, value);
		dev_warn_ratelimited(
			xpon->dev,
			"timed out stopping XG-PON MBI/MPI (%s), raw=0x%08x\n",
			reason, value);
	}
}

void airoha_xpon_clear_mac_errors(struct airoha_xpon *xpon,
                                  bool clear_software_latch)
{
	/* Clear detailed W1C errors before their summary bits. */
	airoha_xgpon_write(xpon, AIROHA_XGPON_FIFO_ERR_STS, U32_MAX);
	airoha_xgpon_write(xpon, AIROHA_XGPON_TX_ERR_STS, U32_MAX);
	airoha_xgpon_write(xpon, AIROHA_XGPON_RX_ERR_STS, U32_MAX);
	airoha_xgpon_write(xpon, AIROHA_XGPON_DBG_BWM_CHK_STS, U32_MAX);
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_STATUS,
	                   AIROHA_XGPON_INT_ERROR_MASK);

	if (clear_software_latch) {
		WRITE_ONCE(xpon->stats.latched_fifo_error, 0);
		WRITE_ONCE(xpon->stats.latched_tx_error, 0);
		WRITE_ONCE(xpon->stats.latched_rx_error, 0);
		WRITE_ONCE(xpon->stats.latched_bwm_check, 0);
	}
}

static int airoha_xpon_xgpon_set_tx_interface_stop(struct airoha_xpon *xpon,
                                                   u32 stop_bit, u32 done_bit,
                                                   bool stop)
{
	u32 value;

	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_MBI_MPI_STOP, stop_bit,
	                         stop ? stop_bit : 0);
	if (!stop)
		return 0;

	/* stop_done signals that the corresponding interface is quiescent. */
	return readl_poll_timeout_atomic(xpon->xgpon_base +
	                                         AIROHA_XGPON_MBI_MPI_STOP,
	                                 value, value & done_bit, 1, 3000);
}

static int airoha_xpon_xgpon_resync_tx_locked(struct airoha_xpon *xpon)
{
	u32 profile_valid, value;
	bool mbi_stopped = false;
	bool mpi_stopped = false;
	int ret;

	lockdep_assert_held(&xpon->state_lock);
	mutex_lock(&xpon->ploam_lock);

	profile_valid = airoha_xgpon_read(xpon, AIROHA_XGPON_US_PROF_VLD);
	airoha_xgpon_write(xpon, AIROHA_XGPON_US_PROF_VLD,
	                   profile_valid & ~AIROHA_XGPON_US_PROFILE_VALID_MASK);

	mbi_stopped = true;
	ret = airoha_xpon_xgpon_set_tx_interface_stop(
		xpon, AIROHA_XGPON_MBI_TX_STOP, AIROHA_XGPON_MBI_TX_STOP_DONE,
		true);
	if (ret)
		goto out_restore;

	/* Match vendor gponDevSwResyncCompleteProcess(): drain TX align FIFO first. */
	ret = readl_poll_timeout_atomic(
		xpon->xgpon_base + AIROHA_XGPON_DBG_TX_ALIGN_FIFO_STS, value,
		!(value & AIROHA_XGPON_TX_ALIGN_FIFO_USED_MASK), 1, 3000);
	if (ret)
		goto out_restore;

	mpi_stopped = true;
	ret = airoha_xpon_xgpon_set_tx_interface_stop(
		xpon, AIROHA_XGPON_MPI_TX_STOP, AIROHA_XGPON_MPI_TX_STOP_DONE,
		true);
	if (ret)
		goto out_restore;

	/* Software resync uses the current OLT EqD when DBG_RESYNC is submitted. */
	airoha_xgpon_write(xpon, AIROHA_XGPON_EQD, xpon->eqd);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_DBG_RESYNC,
	                         AIROHA_XGPON_SW_RESYNC_MASK,
	                         AIROHA_XGPON_SW_RESYNC_MASK);
	readl_poll_timeout_atomic(xpon->xgpon_base + AIROHA_XGPON_DBG_RESYNC,
	                          value, value & AIROHA_XGPON_TX_SYNC_READY, 1,
	                          3000);

	/* Restore MPI first; TX sync ready gates MBI and profile restoration. */
	airoha_xpon_xgpon_set_tx_interface_stop(xpon, AIROHA_XGPON_MPI_TX_STOP,
	                                        AIROHA_XGPON_MPI_TX_STOP_DONE,
	                                        false);
	mpi_stopped = false;
	ret = readl_poll_timeout_atomic(
		xpon->xgpon_base + AIROHA_XGPON_DBG_RESYNC, value,
		value & AIROHA_XGPON_TX_SYNC_READY, 1, 200);

out_restore:
	if (mpi_stopped)
		airoha_xpon_xgpon_set_tx_interface_stop(
			xpon, AIROHA_XGPON_MPI_TX_STOP,
			AIROHA_XGPON_MPI_TX_STOP_DONE, false);
	if (mbi_stopped)
		airoha_xpon_xgpon_set_tx_interface_stop(
			xpon, AIROHA_XGPON_MBI_TX_STOP,
			AIROHA_XGPON_MBI_TX_STOP_DONE, false);
	airoha_xgpon_write(xpon, AIROHA_XGPON_US_PROF_VLD, profile_valid);
	mutex_unlock(&xpon->ploam_lock);

	return ret;
}

void airoha_xpon_set_onu_state(struct airoha_xpon *xpon,
                               enum airoha_xgpon_onu_state state)
{
	/* ACTIVATION_ST commits the ONU-ID, EqD, and T-CONT settings together. */
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_ACTIVATION_ST,
	                         AIROHA_XGPON_ACTIVATION_STATE_MASK,
	                         FIELD_PREP(AIROHA_XGPON_ACTIVATION_STATE_MASK,
	                                    state));
	xpon->onu_state = state;
	airoha_xpon_leds_update(xpon);
}

void airoha_xpon_update_omci_link(struct airoha_xpon *xpon)
{
	const struct airoha_xpon_mode_info *mode;
	u32 key_index;
	bool ready;

	mode = airoha_xpon_mode_info(xpon->active_mode);
	if (!xpon->active_mode_valid || !mode ||
	    mode->control_protocol != AIROHA_XPON_CONTROL_OMCI || !xpon->omci)
		return;

	ready = xpon->onu_state == AIROHA_XGPON_O5 &&
	        xpon->onu_id != AIROHA_XGPON_BROADCAST_ID &&
	        xpon->crypto.default_ploam_ik_programmed &&
	        xpon->crypto.activation_keys_programmed &&
	        READ_ONCE(xpon->tx_armed);
	key_index = airoha_xgpon_read(xpon, AIROHA_XGPON_CUR_KIDX);
	airoha_xpon_omci_set_link(xpon->omci, ready,
	                          ready ? xpon->onu_id :
	                                  AIROHA_XGPON_BROADCAST_ID,
	                          !!(key_index & AIROHA_XGPON_CUR_OIK_INDEX));
}

static void airoha_xpon_xgpon_program_identity(struct airoha_xpon *xpon)
{
	const struct airoha_xpon_identity *identity =
		&xpon->identity.active_identity;
	unsigned int i;

	if (identity->serial_configured) {
		airoha_xgpon_write(
			xpon, AIROHA_XGPON_VENDOR_ID,
			airoha_xpon_bytes_to_u32(identity->serial_number));
		airoha_xgpon_write(
			xpon, AIROHA_XGPON_VS_SN,
			airoha_xpon_bytes_to_u32(identity->serial_number + 4));
	}

	/* Registration-ID words map to RGS_ID registers in reverse order. */
	for (i = 0; i < 9; i++)
		airoha_xgpon_write(
			xpon, AIROHA_XGPON_RGS_ID3_0 + i * 4,
			airoha_xpon_bytes_to_u32(identity->registration_id +
		                                 (8 - i) * 4));
}

irqreturn_t airoha_xpon_xgpon_phy_irq(struct airoha_xpon *xpon)
{
	u32 events, status, sync;

	status = airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_INT_STATUS);
	events = status & AIROHA_XGPON_PHY_INT_RX_MASK;
	if (!events)
		return IRQ_NONE;

	/* SPI 43 status is W1C; link_work serializes PMA calibration. */
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_INT_STATUS, events);
	if (READ_ONCE(xpon->stopping))
		return IRQ_HANDLED;

	/* SYNC_OK and LOF may coexist; the current XGTC state resolves the signal. */
	if ((events &
	     (AIROHA_XGPON_PHY_INT_RX_SYNC_OK | AIROHA_XGPON_PHY_INT_RX_LOF)) ==
	    (AIROHA_XGPON_PHY_INT_RX_SYNC_OK | AIROHA_XGPON_PHY_INT_RX_LOF)) {
		sync = airoha_pon_phy_read(xpon,
		                           AIROHA_XGPON_PHY_DBG_RX_SYNC_ST);
		if (FIELD_GET(AIROHA_XGPON_PHY_RX_SYNC_MASK, sync) ==
		    AIROHA_XGPON_PHY_RX_SYNC_IN)
			events &= ~AIROHA_XGPON_PHY_INT_RX_LOF;
		else
			events &= ~AIROHA_XGPON_PHY_INT_RX_SYNC_OK;
	}

	atomic_or(events, &xpon->phy_events);
	xpon->stats.phy_irq_count++;
	if (events & AIROHA_XGPON_PHY_INT_RX_RDY)
		xpon->stats.phy_rx_ready_count++;
	if (events & AIROHA_XGPON_PHY_INT_RX_SYNC_OK)
		xpon->stats.phy_sync_count++;
	if (events & AIROHA_XGPON_PHY_INT_RX_LOS)
		xpon->stats.phy_los_count++;
	if (events & AIROHA_XGPON_PHY_INT_RX_LOF)
		xpon->stats.phy_lof_count++;

	if (events &
	    (AIROHA_XGPON_PHY_INT_RX_LOS | AIROHA_XGPON_PHY_INT_RX_RDY))
		mod_delayed_work(system_wq, &xpon->link_work, 0);
	else
		queue_delayed_work(system_wq, &xpon->link_work, 0);
	return IRQ_HANDLED;
}

static unsigned int rx_mbi_threshold = 100;
module_param(rx_mbi_threshold, uint, 0644);
MODULE_PARM_DESC(
	rx_mbi_threshold,
	"RX MBI overruns per 10 seconds with stalled RX_MBI_PKT_CNT for MAC recovery (0 disables)");

static void airoha_xpon_count_mbi_overrun(struct airoha_xpon *xpon,
                                          u32 mbi_rx_pkt)
{
	unsigned int threshold = READ_ONCE(rx_mbi_threshold);
	unsigned long now = jiffies;
	bool stage2_escalate;

	if (!threshold)
		return;

	/*
	 * Start a new 10-second window on the first overrun, after expiry, or
	 * whenever MBI->GDM2 packets resumed advancing (transient congestion).
	 */
	if (!xpon->mbi_overrun_in_window ||
	    now - xpon->mbi_overrun_window >= 10 * HZ ||
	    mbi_rx_pkt != xpon->mbi_overrun_window_mbi_rx_pkt) {
		if (xpon->mbi_overrun_in_window &&
		    mbi_rx_pkt != xpon->mbi_overrun_window_mbi_rx_pkt)
			xpon->stats.mbi_transient_overrun_count++;
		xpon->mbi_overrun_window = now;
		xpon->mbi_overrun_in_window = 0;
		xpon->mbi_overrun_window_mbi_rx_pkt = mbi_rx_pkt;
		xpon->mbi_overrun_window_triggered = false;
	}

	xpon->mbi_overrun_in_window++;
	/* Trigger at most once per stalled window, even if threshold is lowered. */
	if (!xpon->mbi_overrun_window_triggered &&
	    xpon->mbi_overrun_in_window >= threshold) {
		if (atomic_read(&xpon->mac_restart_pending))
			return;
		xpon->mbi_overrun_window_triggered = true;
		/*
		 * Escalating an unrecovered Stage 1 soft reset to Stage 2 is
		 * part of the same wedge incident and must not burn a second
		 * rate-limit token.
		 */
		stage2_escalate =
			smp_load_acquire(&xpon->mbi_soft_reset_pending) &&
			mbi_rx_pkt == xpon->mbi_soft_reset_mbi_rx_pkt;
		if (stage2_escalate || __ratelimit(&xpon->mbi_restart_limit)) {
			xpon->stats.mbi_recovery_requested_count++;
			atomic_cmpxchg(&xpon->mac_restart_pending, 0,
			               AIROHA_XPON_RESTART_MBI_OVERRUN);
		} else {
			xpon->stats.mbi_recovery_suppressed_count++;
			dev_warn_ratelimited(
				xpon->dev,
				"RX MBI overrun MAC recovery rate-limited\n");
		}
	}
}

irqreturn_t airoha_xpon_xgpon_irq(struct airoha_xpon *xpon)
{
	u32 enabled, events, status;
	u32 fifo_error = 0, tx_error = 0, rx_error = 0, bwm_check = 0;
	u32 tx_align_fifo = 0, xgem_rx = 0, mbi_rx_pkt = 0;
	bool first_mbi_snapshot = false;

	status = airoha_xgpon_read(xpon, AIROHA_XGPON_INT_STATUS);
	enabled = airoha_xgpon_read(xpon, AIROHA_XGPON_INT_ENABLE);
	events = status & enabled;
	if (!events)
		return IRQ_NONE;

	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_STATUS, events);
	if (READ_ONCE(xpon->stopping))
		return IRQ_HANDLED;

	if (events & AIROHA_XGPON_INT_SN_REQUEST)
		xpon->stats.sn_request_count++;
	if (events & AIROHA_XGPON_INT_SN_SENT)
		xpon->stats.sn_sent_count++;
	if (events & AIROHA_XGPON_INT_RANGING_REQUEST) {
		u32 key_index;

		xpon->stats.ranging_request_count++;
		key_index = airoha_xgpon_read(xpon, AIROHA_XGPON_CUR_KIDX);
		if (!(key_index & AIROHA_XGPON_CUR_PIK_INDEX) &&
		    !(key_index & AIROHA_XGPON_CUR_OIK_INDEX))
			WRITE_ONCE(xpon->crypto.o4_key_switch_observed, true);
	}
	if (events & AIROHA_XGPON_INT_REGISTRATION_SENT)
		xpon->stats.registration_sent_count++;

	if (events & AIROHA_XGPON_INT_ERROR_MASK) {
		bool mbi_overrun;

		fifo_error = airoha_xgpon_read(xpon, AIROHA_XGPON_FIFO_ERR_STS);
		tx_error = airoha_xgpon_read(xpon, AIROHA_XGPON_TX_ERR_STS);
		rx_error = airoha_xgpon_read(xpon, AIROHA_XGPON_RX_ERR_STS);
		bwm_check =
			airoha_xgpon_read(xpon, AIROHA_XGPON_DBG_BWM_CHK_STS);
		tx_align_fifo = airoha_xgpon_read(
			xpon, AIROHA_XGPON_DBG_TX_ALIGN_FIFO_STS);
		mbi_overrun =
			!!(fifo_error & AIROHA_XGPON_FIFO_ERR_RX_MBI_OVERRUN_MASK);
		WRITE_ONCE(xpon->stats.latched_fifo_error,
		           READ_ONCE(xpon->stats.latched_fifo_error) |
		                   fifo_error);
		WRITE_ONCE(xpon->stats.latched_tx_error,
		           READ_ONCE(xpon->stats.latched_tx_error) | tx_error);
		WRITE_ONCE(xpon->stats.latched_rx_error,
		           READ_ONCE(xpon->stats.latched_rx_error) | rx_error);
		WRITE_ONCE(xpon->stats.latched_bwm_check,
		           READ_ONCE(xpon->stats.latched_bwm_check) |
		                   bwm_check);
		xpon->stats.mac_error_irq_count++;
		if (fifo_error & AIROHA_XGPON_FIFO_ERR_RX_MBI_HEADER_OVERRUN)
			xpon->stats.rx_mbi_header_overrun_irq_count++;
		if (fifo_error & AIROHA_XGPON_FIFO_ERR_RX_MBI_PAYLOAD_OVERRUN)
			xpon->stats.rx_mbi_payload_overrun_irq_count++;
		if (mbi_overrun) {
			xgem_rx = airoha_xgpon_read(xpon,
			                            AIROHA_XGPON_RX_XGEM_CNT);
			mbi_rx_pkt = airoha_xgpon_read(
				xpon, AIROHA_XGPON_RX_MBI_PKT_CNT);
			if (!READ_ONCE(xpon->stats.first_mbi_overrun_recorded)) {
				xpon->stats.first_mbi_overrun_jiffies = jiffies;
				xpon->stats.first_mbi_overrun_fifo_error =
					fifo_error;
				xpon->stats.first_mbi_overrun_tx_error =
					tx_error;
				xpon->stats.first_mbi_overrun_rx_error =
					rx_error;
				xpon->stats.first_mbi_overrun_bwm_check =
					bwm_check;
				xpon->stats.first_mbi_overrun_tx_align_fifo =
					tx_align_fifo;
				xpon->stats.first_mbi_overrun_xgem_rx = xgem_rx;
				xpon->stats.first_mbi_overrun_mbi_rx_pkt =
					mbi_rx_pkt;
				smp_store_release(
					&xpon->stats.first_mbi_overrun_recorded,
					true);
				first_mbi_snapshot = true;
			}
		}

		airoha_xgpon_write(xpon, AIROHA_XGPON_FIFO_ERR_STS, U32_MAX);
		airoha_xgpon_write(xpon, AIROHA_XGPON_TX_ERR_STS, U32_MAX);
		airoha_xgpon_write(xpon, AIROHA_XGPON_RX_ERR_STS, U32_MAX);
		airoha_xgpon_write(xpon, AIROHA_XGPON_DBG_BWM_CHK_STS, U32_MAX);

		if ((events & AIROHA_XGPON_INT_TX_ERROR) &&
		    (tx_error & AIROHA_XGPON_TX_ERR_LATE_START)) {
			xpon->stats.tx_late_error_count++;
			atomic_set(&xpon->tx_resync_pending, 1);
			mod_delayed_work(system_wq, &xpon->link_work, 0);
		}

		if (mbi_overrun)
			airoha_xpon_count_mbi_overrun(xpon, mbi_rx_pkt);
	}

	if ((events & AIROHA_XGPON_INT_PLOAMD_RECV) &&
	    airoha_xpon_drain_ploamd(xpon) == AIROHA_XGPON_PLOAMD_MAX_DRAIN)
		dev_warn_ratelimited(
			xpon->dev,
			"PLOAMd FIFO drain reached the per-IRQ safety limit\n");
	if (atomic_read(&xpon->mac_restart_pending) ||
	    atomic_read(&xpon->data_path_retry_pending))
		mod_delayed_work(system_wq, &xpon->link_work, 0);

	/* Defer synchronous console logging until W1C clears, PLOAMd, and work queueing finish. */
	if (first_mbi_snapshot)
		dev_warn(
			xpon->dev,
			"first XG-PON RX MBI overrun: fifo=0x%08x tx=0x%08x rx=0x%08x bwm=0x%08x tx_align=0x%08x xgem_rx=%u mbi_rx=%u\n",
			fifo_error, tx_error, rx_error, bwm_check,
			tx_align_fifo, xgem_rx, mbi_rx_pkt);
	else if (events & AIROHA_XGPON_INT_ERROR_MASK)
		dev_warn_ratelimited(
			xpon->dev,
			"XG-PON MAC error: int=0x%08x fifo=0x%08x tx=0x%08x rx=0x%08x bwm=0x%08x tx_align=0x%08x\n",
			(u32)(events & AIROHA_XGPON_INT_ERROR_MASK), fifo_error,
			tx_error, rx_error, bwm_check, tx_align_fifo);

	return IRQ_HANDLED;
}

void airoha_xpon_xgpon_mask_irqs(struct airoha_xpon *xpon)
{
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_ENABLE, 0);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_INT_ENABLE, 0);
}

bool airoha_xpon_xgpon_los(struct airoha_xpon *xpon)
{
	return !!(airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_SFP_STA) &
	          AIROHA_XGPON_PHY_SFP_RX_LOS);
}

static void airoha_xpon_xgpon_hold_digital_rx_reset(struct airoha_xpon *xpon)
{
	u32 rx_ctrl;

	rx_ctrl = airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_RESET_CTRL);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_RESET_CTRL,
	                     rx_ctrl & ~AIROHA_XGPON_PHY_RESET_MASK);
}

static int airoha_xpon_xgpon_release_digital_rx_reset(struct airoha_xpon *xpon)
{
	u32 rx_ctrl;

	rx_ctrl = airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_RESET_CTRL);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_RESET_CTRL,
	                     rx_ctrl | AIROHA_XGPON_PHY_RESET_RELEASED);
	usleep_range(1000, 1200);
	rx_ctrl = airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_RESET_CTRL);
	if ((rx_ctrl & AIROHA_XGPON_PHY_RESET_MASK) !=
	    AIROHA_XGPON_PHY_RESET_RELEASED)
		return -EIO;

	return 0;
}

static int airoha_xpon_xgpon_enable_digital_rx(struct airoha_xpon *xpon)
{
	u32 rx_ctrl;

	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_SFP_VLD_LEVEL,
	                     xpon->frontend_link.xgpon_sfp_valid_level);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_INT_ENABLE, 0);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_INT_STATUS,
	                     AIROHA_XGPON_PHY_INT_RX_MASK);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_INT_ENABLE,
	                     AIROHA_XGPON_PHY_INT_RX_MASK);

	rx_ctrl = airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_RX_SYNC_CTRL);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_RX_SYNC_CTRL,
	                     (rx_ctrl & ~AIROHA_XGPON_PHY_RX_MODE_MASK) |
	                             AIROHA_XGPON_PHY_RX_MODE_XGPON |
	                             AIROHA_XGPON_PHY_RX_ENABLE);
	rx_ctrl = airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_RX_SYNC_CTRL);

	return (rx_ctrl &
	        (AIROHA_XGPON_PHY_RX_MODE_MASK | AIROHA_XGPON_PHY_RX_ENABLE)) ==
	                       (AIROHA_XGPON_PHY_RX_MODE_XGPON |
	                        AIROHA_XGPON_PHY_RX_ENABLE) ?
	               0 :
	               -EIO;
}

static int
airoha_xpon_xgpon_reset_and_enable_digital_rx(struct airoha_xpon *xpon)
{
	int ret;

	/* FIRST_PLUG_IN requires a 1 ms hold/release digital reset handoff. */
	airoha_xpon_xgpon_hold_digital_rx_reset(xpon);
	usleep_range(1000, 1200);
	ret = airoha_xpon_xgpon_release_digital_rx_reset(xpon);
	if (ret)
		return ret;

	return airoha_xpon_xgpon_enable_digital_rx(xpon);
}

static int airoha_xpon_xgpon_start_control(struct airoha_xpon *xpon)
{
	if (READ_ONCE(xpon->stopping))
		return -ESHUTDOWN;

	/* Release MAC reset after XGTC synchronization, before O2_3. */
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_ENABLE, 0);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_SW_RST,
	                         AIROHA_XGPON_MAC_RESET_RELEASED,
	                         AIROHA_XGPON_MAC_RESET_RELEASED);
	airoha_xpon_xgpon_counters_start(xpon);
	airoha_xpon_xgpon_release_mac_interfaces(xpon);
	airoha_xgpon_write(xpon, AIROHA_XGPON_US_PROF_VLD, 0);
	if (xgpon_stock_bwmap && xpon->active_mode == AIROHA_XPON_MODE_XGPON)
		airoha_xgpon_write(xpon, AIROHA_XGPON_DBG_BWM_CHK_CTRL,
		                   AIROHA_XGPON_BWM_CHK_CTRL_STOCK);
	airoha_xgpon_update_bits(
		xpon, AIROHA_XGPON_RSP_TIME, AIROHA_XGPON_RESPONSE_TIME_MASK,
		xpon->active_mode == AIROHA_XPON_MODE_XGSPON ?
			AIROHA_XGPON_RESPONSE_TIME_XGSPON :
			AIROHA_XGPON_RESPONSE_TIME_XGPON);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_O23_O4_PLOAMU_CTRL,
	                         AIROHA_XGPON_O23_O4_SOFTWARE_REPLY, 0);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_DBG_CAP_SETTING,
	                         AIROHA_XGPON_DBG_O52_IDLE_ONLY |
	                                 AIROHA_XGPON_DBG_HW_US_OMCI_MIC |
	                                 AIROHA_XGPON_DBG_HW_DS_OMCI_MIC,
	                         AIROHA_XGPON_DBG_O52_IDLE_ONLY |
	                                 AIROHA_XGPON_DBG_HW_US_OMCI_MIC |
	                                 AIROHA_XGPON_DBG_HW_DS_OMCI_MIC);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_DBG_RESYNC,
	                         AIROHA_XGPON_TX_LATE_AUTO_RESYNC, 0);
	airoha_pon_phy_update_bits(xpon, AIROHA_XGPON_PHY_XG_CONTINUE_CTRL,
	                           AIROHA_XGPON_PHY_CONTINUE_MASK, 0);
	airoha_xpon_xgpon_program_identity(xpon);

	xpon->crypto.default_ploam_ik_programmed = false;
	xpon->crypto.activation_keys_programmed = false;
	xpon->crypto.o4_key_switch_observed = false;
	xpon->crypto.generation_runs = 0;
	xpon->crypto.generation_failed_type = 0;
	xpon->crypto.key_control_rx_count = 0;
	xpon->crypto.key_report_tx_count = 0;
	xpon->crypto.key_exchange_completed_count = 0;
	xpon->crypto.key_exchange_error_count = 0;
	airoha_xpon_clear_assignment(xpon);
	airoha_xpon_clear_tconts(xpon);
	airoha_xpon_set_onu_state(xpon, AIROHA_XGPON_O2_3);

	/* Clear bootloader state before enabling activation interrupts. */
	airoha_xpon_drain_ploamd(xpon);
	airoha_xpon_clear_mac_errors(xpon, true);
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_STATUS,
	                   AIROHA_XGPON_INT_ACTIVATION_MASK |
	                           AIROHA_XGPON_INT_ERROR_MASK);
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_ENABLE,
	                   AIROHA_XGPON_INT_ACTIVATION_MASK |
	                           AIROHA_XGPON_INT_FIFO_ERROR);
	xpon->xgpon_irq_enabled = true;
	xpon->mac_initialized = true;
	xpon->lifecycle = AIROHA_XPON_PROTOCOL_ACTIVATING;

	dev_info(
		xpon->dev,
		"XGTC in sync; MAC entered O2_3, SN=%s, BEN/upstream TX remains disabled\n",
		xpon->identity.active_identity.serial_configured ?
			"configured" :
			"missing");

	return 0;
}

int airoha_xpon_xgpon_prepare(struct airoha_xpon *xpon)
{
	/* Hold the XG-PON MAC in reset during PMA initialization. */
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_ENABLE, 0);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_MBI_MPI_STOP,
	                         AIROHA_XGPON_MBI_MPI_STOP_MASK,
	                         AIROHA_XGPON_MBI_MPI_STOP_MASK);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_SW_RST,
	                         AIROHA_XGPON_MAC_RESET_RELEASED, 0);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_SFP_VLD_LEVEL,
	                     xpon->frontend_link.xgpon_sfp_valid_level);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_INT_ENABLE, 0);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_INT_STATUS,
	                     AIROHA_XGPON_PHY_INT_RX_MASK);
	xpon->lifecycle = AIROHA_XPON_WAIT_OPTICAL_SIGNAL;

	return 0;
}

int airoha_xpon_xgpon_start_rx(struct airoha_xpon *xpon)
{
	enum airoha_pcs_pon_mode pcs_mode;
	bool retrain;
	u32 onu_id;
	int ret;

	pcs_mode = xpon->active_mode == AIROHA_XPON_MODE_XGSPON ?
	                   AIROHA_PCS_PON_MODE_XGSPON :
	                   AIROHA_PCS_PON_MODE_XGPON;
	retrain = xpon->pcs_profile_valid && xpon->pcs_profile == pcs_mode;
	if (!retrain) {
		ret = airoha_pcs_pon_config_rx(
			xpon->pcs, pcs_mode,
			xpon->frontend_link.pma_xpon_setting0,
			xpon->frontend_link.pma_xpon_setting1);
		if (!ret) {
			xpon->pcs_profile = pcs_mode;
			xpon->pcs_profile_valid = true;
		}
	} else {
		usleep_range(2000, 2500);
		airoha_xpon_xgpon_hold_digital_rx_reset(xpon);
		usleep_range(1000, 1200);
		ret = airoha_pcs_pon_retrain_rx(xpon->pcs);
		if (ret) {
			airoha_xpon_xgpon_release_digital_rx_reset(xpon);
			return ret;
		}
		usleep_range(1000, 1200);
	}
	if (ret)
		return ret;
	xpon->lifecycle = AIROHA_XPON_PMA_CONFIGURED;

	if (retrain) {
		ret = airoha_xpon_xgpon_release_digital_rx_reset(xpon);
		if (!ret)
			ret = airoha_xpon_xgpon_enable_digital_rx(xpon);
		if (!ret)
			usleep_range(8000, 9000);
	} else {
		ret = airoha_xpon_xgpon_reset_and_enable_digital_rx(xpon);
	}
	if (ret)
		return ret;

	xpon->lifecycle = AIROHA_XPON_WAIT_LINE_SYNC;
	xpon->rx_active = true;
	xpon->stats.rx_start_count++;
	xpon->no_sync_since = jiffies;

	onu_id = airoha_xgpon_read(xpon, AIROHA_XGPON_ONU_ID);
	dev_info(
		xpon->dev,
		"XG-PON RX started, irq=%d, ONU-ID=%lu (%s), burst TX remains disabled\n",
		xpon->mac_irq, FIELD_GET(AIROHA_XGPON_ONU_ID_MASK, onu_id),
		onu_id & AIROHA_XGPON_ONU_ID_VALID ? "valid" : "invalid");

	return 0;
}

static const u32 airoha_xpon_xgpon_counter_registers[AIROHA_XPON_MIB_COUNT] = {
	[AIROHA_XPON_MIB_XGTC_RX] = AIROHA_XGPON_RX_XGTC_CNT,
	[AIROHA_XPON_MIB_BURSTS_TX] = AIROHA_XGPON_TX_BURST_CNT,
	[AIROHA_XPON_MIB_PLOAMD_RX] = AIROHA_XGPON_RX_PLOAMD_CNT,
	[AIROHA_XPON_MIB_PLOAMU_TX] = AIROHA_XGPON_TX_PLOAMU_CNT,
	[AIROHA_XPON_MIB_XGEM_RX] = AIROHA_XGPON_RX_XGEM_CNT,
	[AIROHA_XPON_MIB_XGEM_TX] = AIROHA_XGPON_TX_XGEM_CNT,
};

void airoha_xpon_xgpon_counters_start(struct airoha_xpon *xpon)
{
	unsigned int i;

	lockdep_assert_held(&xpon->state_lock);
	for (i = 0; i < ARRAY_SIZE(airoha_xpon_xgpon_counter_registers); i++)
		xpon->stats.mib_last[i] = airoha_xgpon_read(
			xpon, airoha_xpon_xgpon_counter_registers[i]);
}

void airoha_xpon_xgpon_counters_update(struct airoha_xpon *xpon)
{
	unsigned int i;

	lockdep_assert_held(&xpon->state_lock);
	if (!xpon->rx_active || !xpon->mac_initialized)
		return;

	/* u32 subtraction accounts for hardware counter wrap across MAC activations. */
	for (i = 0; i < ARRAY_SIZE(airoha_xpon_xgpon_counter_registers); i++) {
		u32 value = airoha_xgpon_read(
			xpon, airoha_xpon_xgpon_counter_registers[i]);

		xpon->stats.mib_total[i] +=
			(u32)(value - xpon->stats.mib_last[i]);
		xpon->stats.mib_last[i] = value;
	}
}

void airoha_xpon_xgpon_stop_rx(struct airoha_xpon *xpon)
{
	u32 rx_ctrl;
	int ret;

	if (xpon->xgpon_irq_enabled) {
		airoha_xgpon_write(xpon, AIROHA_XGPON_INT_ENABLE, 0);
		xpon->xgpon_irq_enabled = false;
		synchronize_irq(xpon->mac_irq);
	}
	atomic_set(&xpon->tx_resync_pending, 0);
	atomic_set(&xpon->mac_restart_pending, 0);
	xpon->mbi_overrun_in_window = 0;
	xpon->mbi_overrun_window_triggered = false;
	WRITE_ONCE(xpon->mbi_soft_reset_pending, false);

	airoha_xpon_xgpon_counters_update(xpon);
	ret = airoha_pcs_pon_stop_rx(xpon->pcs);
	if (ret)
		dev_warn_ratelimited(xpon->dev, "PON PMA PLUG_OUT failed: %d\n",
		                     ret);
	rx_ctrl = airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_RX_SYNC_CTRL);
	airoha_pon_phy_write(xpon, AIROHA_XGPON_PHY_RX_SYNC_CTRL,
	                     rx_ctrl & ~AIROHA_XGPON_PHY_RX_ENABLE);
	if (xpon->mac_initialized)
		airoha_xpon_xgpon_stop_mac_interfaces(xpon, "rx-deactivate");
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_SW_RST,
	                         AIROHA_XGPON_MAC_RESET_RELEASED, 0);
	airoha_xpon_clear_assignment(xpon);
	xpon->onu_state = AIROHA_XGPON_O1;
	xpon->mac_initialized = false;
	xpon->crypto.default_ploam_ik_programmed = false;
	xpon->crypto.activation_keys_programmed = false;
	xpon->crypto.o4_key_switch_observed = false;
	xpon->burst_profile_programmed = false;
	xpon->rx_active = false;
	xpon->lifecycle = AIROHA_XPON_WAIT_OPTICAL_SIGNAL;
}

void airoha_xpon_xgpon_restart_mac(struct airoha_xpon *xpon, const char *reason)
{
	u32 tx_align_before = 0, tx_align_after;

	xpon->stats.mac_restart_count++;
	airoha_xpon_xgpon_counters_update(xpon);
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_ENABLE, 0);
	xpon->xgpon_irq_enabled = false;
	synchronize_irq(xpon->mac_irq);
	atomic_set(&xpon->tx_resync_pending, 0);
	atomic_set(&xpon->mac_restart_pending, 0);
	xpon->mbi_overrun_in_window = 0;
	xpon->mbi_overrun_window_triggered = false;
	WRITE_ONCE(xpon->mbi_soft_reset_pending, false);
	if (xpon->mac_initialized) {
		tx_align_before = airoha_xgpon_read(
			xpon, AIROHA_XGPON_DBG_TX_ALIGN_FIFO_STS);
		if ((airoha_xgpon_read(xpon, AIROHA_XGPON_MBI_MPI_STOP) &
		     AIROHA_XGPON_MBI_MPI_STOP_MASK) !=
		    AIROHA_XGPON_MBI_MPI_STOP_MASK)
			airoha_xpon_xgpon_stop_mac_interfaces(xpon, reason);
	}
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_SW_RST,
	                         AIROHA_XGPON_MAC_RESET_RELEASED, 0);
	tx_align_after =
		airoha_xgpon_read(xpon, AIROHA_XGPON_DBG_TX_ALIGN_FIFO_STS);
	airoha_xpon_clear_assignment(xpon);
	airoha_xpon_set_onu_state(xpon, AIROHA_XGPON_O1);
	xpon->mac_initialized = false;
	xpon->crypto.default_ploam_ik_programmed = false;
	xpon->crypto.activation_keys_programmed = false;
	xpon->crypto.o4_key_switch_observed = false;
	xpon->burst_profile_programmed = false;
	xpon->lifecycle = AIROHA_XPON_WAIT_LINE_SYNC;

	dev_info(
		xpon->dev,
		"XG-PON MAC epoch reset (%s); PHY RX retained, tx_align=0x%08x->0x%08x\n",
		reason, tx_align_before, tx_align_after);
}

static void airoha_xpon_xgpon_stop_for_soft_reset(struct airoha_xpon *xpon,
                                                  bool *rx_timed_out,
                                                  u32 *rx_raw)
{
	u32 rx_mask = AIROHA_XGPON_MBI_RX_STOP | AIROHA_XGPON_MPI_RX_STOP;
	u32 rx_done = AIROHA_XGPON_MBI_RX_STOP_DONE |
	              AIROHA_XGPON_MPI_RX_STOP_DONE;
	u32 tx_mask = AIROHA_XGPON_MBI_TX_STOP | AIROHA_XGPON_MPI_TX_STOP;
	u32 tx_done = AIROHA_XGPON_MBI_TX_STOP_DONE |
	              AIROHA_XGPON_MPI_TX_STOP_DONE;
	u32 value;
	int ret;

	/*
	 * Stop RX first while TX keeps running so a wedged MBI_RX_STOP_DONE
	 * cannot silence upstream DBA bursts and cause the OLT to drop grants.
	 * Keep this window free of console printk until SW_RST is released.
	 */
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_MBI_MPI_STOP, rx_mask,
	                         rx_mask);
	ret = readl_poll_timeout_atomic(
		xpon->xgpon_base + AIROHA_XGPON_MBI_MPI_STOP, value,
		(value & rx_done) == rx_done, 1, 100);
	*rx_timed_out = !!ret;
	*rx_raw = value;
	if (ret) {
		xpon->stats.mbi_stop_timeout_count++;
		WRITE_ONCE(xpon->stats.last_mbi_stop_timeout_raw, value);
	}

	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_MBI_MPI_STOP, tx_mask,
	                         tx_mask);
	readl_poll_timeout_atomic(xpon->xgpon_base + AIROHA_XGPON_MBI_MPI_STOP,
	                          value, (value & tx_done) == tx_done, 1, 100);
}

void airoha_xpon_xgpon_recover_mbi_overrun(struct airoha_xpon *xpon)
{
	u32 int_enable, key_index, kidx_set, value;
	u32 onu_id_before, act_before, eqd_before, prof_before;
	u32 ds_aes_before, us_aes_before;
	u32 onu_id_after, act_after, eqd_after, prof_after;
	u32 ds_aes_after, us_aes_after;
	u32 mbi_rx_baseline, xgem_rx_baseline, tx_bursts_baseline;
	u32 rx_stop_raw = 0;
	u32 us_aes_mask = AIROHA_XGPON_US_AES_KEY_VALID |
	                  AIROHA_XGPON_US_AES_KEY_INDEX;
	bool rx_stop_timed_out = false;
	int ret;

	lockdep_assert_held(&xpon->state_lock);

	if (!xpon->mac_initialized || xpon->onu_state != AIROHA_XGPON_O5) {
		airoha_xpon_xgpon_restart_mac(xpon, "RX MBI overrun");
		return;
	}

	if (READ_ONCE(xpon->mbi_soft_reset_pending)) {
		u32 mbi_rx_pkt =
			airoha_xgpon_read(xpon, AIROHA_XGPON_RX_MBI_PKT_CNT);
		u32 tx_bursts =
			airoha_xgpon_read(xpon, AIROHA_XGPON_TX_BURST_CNT);

		WRITE_ONCE(xpon->mbi_soft_reset_pending, false);
		if (mbi_rx_pkt == xpon->mbi_soft_reset_mbi_rx_pkt ||
		    tx_bursts == xpon->mbi_soft_reset_tx_bursts) {
			xpon->stats.mbi_soft_reset_fallback_count++;
			airoha_xpon_xgpon_restart_mac(
				xpon, "RX MBI overrun stage2 fallback");
			return;
		}
		xpon->stats.mbi_soft_reset_success_count++;
	}

	/*
	 * Stage 1: in-place MAC soft reset preserving O5/ONU-ID/EqD/GEM/T-CONT
	 * state (matching vendor gpon_err_reset(0)), avoiding OLT re-ranging
	 * and PPPoE drop when SW_RST only resets MAC datapath FIFOs/FSMs.
	 */
	airoha_xpon_xgpon_counters_update(xpon);
	int_enable = airoha_xgpon_read(xpon, AIROHA_XGPON_INT_ENABLE);
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_ENABLE, 0);
	xpon->xgpon_irq_enabled = false;
	synchronize_irq(xpon->mac_irq);
	atomic_set(&xpon->mac_restart_pending, 0);
	xpon->mbi_overrun_in_window = 0;
	xpon->mbi_overrun_window_triggered = false;

	mutex_lock(&xpon->ploam_lock);
	key_index = airoha_xgpon_read(xpon, AIROHA_XGPON_CUR_KIDX);
	onu_id_before = airoha_xgpon_read(xpon, AIROHA_XGPON_ONU_ID);
	act_before = airoha_xgpon_read(xpon, AIROHA_XGPON_ACTIVATION_ST);
	eqd_before = airoha_xgpon_read(xpon, AIROHA_XGPON_EQD);
	prof_before = airoha_xgpon_read(xpon, AIROHA_XGPON_US_PROF_VLD);
	ds_aes_before = airoha_xgpon_read(xpon, AIROHA_XGPON_DS_AES_KEY_VLD);
	us_aes_before = airoha_xgpon_read(xpon, AIROHA_XGPON_US_AES_KEY_CTRL);

	airoha_xpon_xgpon_stop_for_soft_reset(xpon, &rx_stop_timed_out,
	                                      &rx_stop_raw);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_SW_RST,
	                         AIROHA_XGPON_MAC_RESET_RELEASED, 0);
	/*
	 * Kernel airoha_eth P0 hook point: once exported for PON GDM2, pulse
	 * GDMA2_CHN_RLS(0x1fb51520) bit 24 (MBI_RX_TERMINATE) while SW_RST=0.
	 */
	udelay(10);
	airoha_xgpon_update_bits(xpon, AIROHA_XGPON_SW_RST,
	                         AIROHA_XGPON_MAC_RESET_RELEASED,
	                         AIROHA_XGPON_MAC_RESET_RELEASED);
	/* Re-baseline MIB counters immediately so fallback restart_mac() cannot underflow. */
	airoha_xpon_xgpon_counters_start(xpon);

	onu_id_after = airoha_xgpon_read(xpon, AIROHA_XGPON_ONU_ID);
	act_after = airoha_xgpon_read(xpon, AIROHA_XGPON_ACTIVATION_ST);
	eqd_after = airoha_xgpon_read(xpon, AIROHA_XGPON_EQD);
	prof_after = airoha_xgpon_read(xpon, AIROHA_XGPON_US_PROF_VLD);
	ds_aes_after = airoha_xgpon_read(xpon, AIROHA_XGPON_DS_AES_KEY_VLD);
	us_aes_after = airoha_xgpon_read(xpon, AIROHA_XGPON_US_AES_KEY_CTRL);
	if (onu_id_after != onu_id_before ||
	    FIELD_GET(AIROHA_XGPON_ACTIVATION_STATE_MASK, act_after) !=
		    AIROHA_XGPON_O5 ||
	    eqd_after != eqd_before || prof_after != prof_before ||
	    (ds_aes_after & AIROHA_XGPON_DS_AES_UC_VALID_MASK) !=
		    (ds_aes_before & AIROHA_XGPON_DS_AES_UC_VALID_MASK) ||
	    (us_aes_after & us_aes_mask) != (us_aes_before & us_aes_mask)) {
		mutex_unlock(&xpon->ploam_lock);
		xpon->stats.mbi_soft_reset_fallback_count++;
		dev_warn(
			xpon->dev,
			"XG-PON MAC soft reset cleared O5 state (onu=0x%08x->0x%08x act=0x%08x->0x%08x eqd=0x%08x->0x%08x prof=0x%08x->0x%08x ds_aes=0x%08x->0x%08x us_aes=0x%08x->0x%08x); falling back to full MAC restart\n",
			onu_id_before, onu_id_after, act_before, act_after,
			eqd_before, eqd_after, prof_before, prof_after,
			ds_aes_before, ds_aes_after, us_aes_before,
			us_aes_after);
		airoha_xpon_xgpon_restart_mac(xpon,
		                              "RX MBI soft-reset state lost");
		return;
	}

	kidx_set = AIROHA_XGPON_SW_SET_PIK_ENABLE |
	           AIROHA_XGPON_SW_SET_OIK_ENABLE;
	if (key_index & AIROHA_XGPON_CUR_PIK_INDEX)
		kidx_set |= AIROHA_XGPON_SW_SET_PIK_INDEX;
	if (key_index & AIROHA_XGPON_CUR_OIK_INDEX)
		kidx_set |= AIROHA_XGPON_SW_SET_OIK_INDEX;
	airoha_xgpon_write(xpon, AIROHA_XGPON_SW_SET_KIDX, kidx_set);

	airoha_xpon_clear_mac_errors(xpon, false);
	/* Capture RX/TX baselines while MBI/MPI are still quiescent. */
	mbi_rx_baseline = airoha_xgpon_read(xpon, AIROHA_XGPON_RX_MBI_PKT_CNT);
	xgem_rx_baseline = airoha_xgpon_read(xpon, AIROHA_XGPON_RX_XGEM_CNT);
	tx_bursts_baseline = airoha_xgpon_read(xpon, AIROHA_XGPON_TX_BURST_CNT);
	airoha_xpon_xgpon_release_mac_interfaces(xpon);
	ret = readl_poll_timeout_atomic(
		xpon->xgpon_base + AIROHA_XGPON_DBG_RESYNC, value,
		value & AIROHA_XGPON_TX_SYNC_READY, 1, 3000);
	mutex_unlock(&xpon->ploam_lock);
	if (ret) {
		xpon->stats.mbi_soft_reset_fallback_count++;
		dev_warn(
			xpon->dev,
			"XG-PON MAC soft reset lost TX_SYNC_READY (raw=0x%08x); falling back to full MAC restart\n",
			value);
		airoha_xpon_xgpon_restart_mac(
			xpon, "RX MBI soft-reset TX sync lost");
		return;
	}

	xpon->stats.mbi_soft_reset_count++;
	xpon->mbi_soft_reset_jiffies = jiffies;
	xpon->mbi_soft_reset_mbi_rx_pkt = mbi_rx_baseline;
	xpon->mbi_soft_reset_xgem_rx = xgem_rx_baseline;
	xpon->mbi_soft_reset_tx_bursts = tx_bursts_baseline;
	smp_store_release(&xpon->mbi_soft_reset_pending, true);
	airoha_xgpon_write(xpon, AIROHA_XGPON_INT_ENABLE, int_enable);
	xpon->xgpon_irq_enabled = !!int_enable;
	if (rx_stop_timed_out)
		dev_warn_ratelimited(
			xpon->dev,
			"timed out stopping XG-PON MBI/MPI RX (RX MBI soft reset), raw=0x%08x\n",
			rx_stop_raw);
	dev_info(
		xpon->dev,
		"XG-PON RX MBI in-place soft reset completed; O5 preserved (onu=%u, kidx=0x%08x, mbi_rx=%u, tx_bursts=%u)\n",
		xpon->onu_id, key_index, mbi_rx_baseline, tx_bursts_baseline);
}

static bool airoha_xpon_xgpon_check_mbi_soft_reset(struct airoha_xpon *xpon,
                                                   unsigned long *delay)
{
	u32 mbi_rx_pkt, xgem_rx, tx_bursts;
	bool rx_resumed, tx_resumed;

	if (!READ_ONCE(xpon->mbi_soft_reset_pending))
		return false;
	if (!xpon->mac_initialized || xpon->onu_state != AIROHA_XGPON_O5) {
		WRITE_ONCE(xpon->mbi_soft_reset_pending, false);
		return false;
	}

	mbi_rx_pkt = airoha_xgpon_read(xpon, AIROHA_XGPON_RX_MBI_PKT_CNT);
	tx_bursts = airoha_xgpon_read(xpon, AIROHA_XGPON_TX_BURST_CNT);
	rx_resumed = mbi_rx_pkt != xpon->mbi_soft_reset_mbi_rx_pkt;
	tx_resumed = tx_bursts != xpon->mbi_soft_reset_tx_bursts;
	if (rx_resumed && tx_resumed) {
		WRITE_ONCE(xpon->mbi_soft_reset_pending, false);
		xpon->stats.mbi_soft_reset_success_count++;
		dev_info(
			xpon->dev,
			"XG-PON RX MBI in-place soft reset verified; RX/TX resumed (mbi_rx=%u->%u, tx_bursts=%u->%u)\n",
			xpon->mbi_soft_reset_mbi_rx_pkt, mbi_rx_pkt,
			xpon->mbi_soft_reset_tx_bursts, tx_bursts);
		return false;
	}

	/*
	 * Healthy O5 transmits DBA bursts continuously (~8000/s). If TX bursts
	 * stay frozen for 500 ms after soft reset (even when broadcast/multicast
	 * RX resumes), escalate immediately to a full MAC epoch restart.
	 */
	if (!tx_resumed) {
		if (time_after_eq(jiffies,
		                  xpon->mbi_soft_reset_jiffies +
		                          msecs_to_jiffies(500))) {
			WRITE_ONCE(xpon->mbi_soft_reset_pending, false);
			xpon->stats.mbi_soft_reset_fallback_count++;
			dev_warn(
				xpon->dev,
				"XG-PON RX MBI soft reset left TX bursts stalled (tx_bursts=%u, mbi_rx=%u->%u); falling back to full MAC restart\n",
				tx_bursts, xpon->mbi_soft_reset_mbi_rx_pkt,
				mbi_rx_pkt);
			airoha_xpon_xgpon_restart_mac(
				xpon, "RX MBI soft-reset TX stalled");
			*delay = msecs_to_jiffies(AIROHA_XPON_LINK_POLL_MS);
			return true;
		}
		return false;
	}

	xgem_rx = airoha_xgpon_read(xpon, AIROHA_XGPON_RX_XGEM_CNT);
	if (xgem_rx == xpon->mbi_soft_reset_xgem_rx) {
		/*
		 * TX bursts resumed, but no downstream XGEM frames have arrived
		 * yet to prove whether MBI RX resumed. Defer until traffic arrives.
		 */
		xpon->mbi_soft_reset_jiffies = jiffies;
		return false;
	}

	if (time_after_eq(jiffies,
	                  xpon->mbi_soft_reset_jiffies +
	                          msecs_to_jiffies(2000))) {
		WRITE_ONCE(xpon->mbi_soft_reset_pending, false);
		xpon->stats.mbi_soft_reset_fallback_count++;
		dev_warn(
			xpon->dev,
			"XG-PON RX MBI soft reset did not resume RX (xgem=%u->%u, mbi_rx=%u); falling back to full MAC restart\n",
			xpon->mbi_soft_reset_xgem_rx, xgem_rx, mbi_rx_pkt);
		airoha_xpon_xgpon_restart_mac(
			xpon, "RX MBI soft-reset verify timeout");
		*delay = msecs_to_jiffies(AIROHA_XPON_LINK_POLL_MS);
		return true;
	}
	return false;
}

static void airoha_xpon_xgpon_recover_no_sync(struct airoha_xpon *xpon,
                                              unsigned long *delay)
{
	unsigned long deadline;
	bool full_reinit;
	int ret;

	if (!xpon->no_sync_since)
		xpon->no_sync_since = jiffies;
	deadline = xpon->no_sync_since +
	           msecs_to_jiffies(AIROHA_XPON_NO_SYNC_RECOVERY_MS);
	if (time_before(jiffies, deadline)) {
		if (time_before(deadline, jiffies + *delay))
			*delay = deadline - jiffies;
		return;
	}

	xpon->stats.no_ready_recovery_count++;
	full_reinit = (xpon->stats.no_ready_recovery_count + 3) %
	                      AIROHA_XPON_FULL_REINIT_PERIOD ==
	              0;
	airoha_xpon_xgpon_stop_rx(xpon);
	if (full_reinit) {
		airoha_xpon_xgpon_hold_digital_rx_reset(xpon);
		xpon->pcs_profile_valid = false;
		xpon->stats.full_reinit_count++;
		dev_warn_ratelimited(
			xpon->dev,
			"optical signal present without XGTC sync; running full PON PHY reinitialization (recovery %u)\n",
			xpon->stats.no_ready_recovery_count);
	} else {
		dev_warn_ratelimited(
			xpon->dev,
			"optical signal present without XGTC sync; running short PMA recovery (recovery %u)\n",
			xpon->stats.no_ready_recovery_count);
	}

	ret = airoha_xpon_xgpon_start_rx(xpon);
	if (ret) {
		xpon->last_start_error = ret;
		xpon->lifecycle = AIROHA_XPON_ERROR;
		*delay = msecs_to_jiffies(AIROHA_XPON_RETRAIN_RETRY_MS);
	} else {
		xpon->last_start_error = 0;
	}
}

static void airoha_xpon_xgpon_advance_xgtc(struct airoha_xpon *xpon,
                                           unsigned long *delay)
{
	u32 sync = airoha_pon_phy_read(xpon, AIROHA_XGPON_PHY_DBG_RX_SYNC_ST);
	u32 sync_state = FIELD_GET(AIROHA_XGPON_PHY_RX_SYNC_MASK, sync);
	int ret;

	if (sync_state == AIROHA_XGPON_PHY_RX_SYNC_IN) {
		xpon->no_sync_since = 0;
		xpon->stats.no_ready_recovery_count = 0;
		if (!xpon->mac_initialized) {
			ret = airoha_xpon_xgpon_start_control(xpon);
			if (ret) {
				xpon->last_start_error = ret;
				xpon->lifecycle = AIROHA_XPON_ERROR;
				*delay = msecs_to_jiffies(
					AIROHA_XPON_RETRAIN_RETRY_MS);
				return;
			}
		}
		ret = airoha_xpon_try_arm_upstream(xpon);
		if (ret) {
			xpon->last_start_error = ret;
			dev_warn_ratelimited(
				xpon->dev,
				"failed to arm upstream BEN: %d; remaining receive-only and retrying\n",
				ret);
		}
		return;
	}

	if (xpon->mac_initialized) {
		unsigned long deadline;

		if (!xpon->no_sync_since)
			xpon->no_sync_since = jiffies;
		deadline = xpon->no_sync_since +
		           msecs_to_jiffies(AIROHA_XPON_SYNC_LOSS_CONFIRM_MS);
		if (time_before(jiffies, deadline)) {
			if (time_before(deadline, jiffies + *delay))
				*delay = deadline - jiffies;
			return;
		}
		dev_warn_ratelimited(
			xpon->dev,
			"XGTC sync lost; resetting MAC epoch while retaining PHY RX\n");
		airoha_xpon_xgpon_restart_mac(xpon, "PHY LOF");
		*delay = msecs_to_jiffies(AIROHA_XPON_LINK_POLL_MS);
		return;
	}

	airoha_xpon_xgpon_recover_no_sync(xpon, delay);
}

void airoha_xpon_xgpon_advance(struct airoha_xpon *xpon, u32 phy_events,
                               unsigned long *delay)
{
	int ret;

	if (airoha_xpon_xgpon_check_mbi_soft_reset(xpon, delay))
		return;

	if (atomic_xchg(&xpon->tx_resync_pending, 0) && xpon->mac_initialized &&
	    xpon->tx_armed) {
		xpon->stats.tx_resync_count++;
		ret = airoha_xpon_xgpon_resync_tx_locked(xpon);
		if (ret) {
			xpon->stats.tx_resync_failure_count++;
			dev_warn_ratelimited(
				xpon->dev, "XG-PON TX late resync failed: %d\n",
				ret);
		} else {
			dev_info_ratelimited(
				xpon->dev, "XG-PON TX late resync completed\n");
		}
	}

	if ((phy_events & AIROHA_XGPON_PHY_INT_RX_RDY) && xpon->rx_active &&
	    !xpon->mac_initialized)
		airoha_xpon_xgpon_stop_rx(xpon);

	if (!xpon->rx_active) {
		ret = airoha_xpon_xgpon_start_rx(xpon);
		if (ret) {
			xpon->last_start_error = ret;
			xpon->lifecycle = AIROHA_XPON_ERROR;
			*delay = msecs_to_jiffies(AIROHA_XPON_RETRAIN_RETRY_MS);
			dev_err_ratelimited(
				xpon->dev,
				"failed to start PON RX with optical signal present: %d; BEN remains disabled, retrying\n",
				ret);
		} else {
			xpon->last_start_error = 0;
		}
		return;
	}

	airoha_xpon_xgpon_advance_xgtc(xpon, delay);
}
