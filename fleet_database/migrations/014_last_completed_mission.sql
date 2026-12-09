CREATE INDEX missions_last_completed_by_robot
    ON missions (robot_id, finished_at DESC, mission_id DESC)
    WHERE state = 'COMPLETED' AND finished_at IS NOT NULL AND dispatch_final_version IS NOT NULL;
