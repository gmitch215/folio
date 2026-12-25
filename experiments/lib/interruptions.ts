const interruptionText =
	/internal error; reference|reset because its code was updated|script has been upgraded|Lane socket closed/i;

/** Interrupted rows one managed run may repeat; a full run plus these stays within its 640 lane calls. */
export const MAXIMUM_INTERRUPTIONS = 4;

/** Whether a failure is the platform replacing a Durable Object under a call. */
export function interrupted(text: string): boolean {
	return interruptionText.test(text);
}
