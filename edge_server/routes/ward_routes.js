// =============================================================================
// Ward Configuration Routes Dispatcher
// =============================================================================
const wardController = require('../controllers/ward_controller');

async function handleWardRoutes(pathname, req, res, parsedUrl, body) {
  if (pathname === '/api/ward/list' && req.method === 'GET') {
    await wardController.listWards(req, res);
    return true;
  }

  if (pathname === '/api/ward/ips-init' && req.method === 'GET') {
    await wardController.getWardIps(req, res, parsedUrl);
    return true;
  }

  if (pathname === '/api/ward/ips-tag' && (req.method === 'DELETE' || req.method === 'POST')) {
    await wardController.removeWardIpsTag(req, res, parsedUrl, body);
    return true;
  }

  if (pathname === '/api/ward/save-anchor' && req.method === 'POST') {
    await wardController.saveSpatialAnchor(req, res, body);
    return true;
  }

  if ((pathname === '/api/ward/config' || pathname === '/api/ward/get') && req.method === 'GET') {
    await wardController.getWard(req, res, parsedUrl);
    return true;
  }

  if (pathname === '/api/ward/config') {
    if (req.method === 'POST') {
      await wardController.saveWard(req, res, body);
      return true;
    }
    if (req.method === 'DELETE') {
      await wardController.deleteWardRecord(req, res, parsedUrl);
      return true;
    }
  }

  // Placement planner for anchors and the LiDAR (Phase 10): computes, stores nothing
  if (pathname === '/api/ward/placement-plan' && req.method === 'POST') {
    await wardController.planPlacement(req, res, body);
    return true;
  }

  if (pathname === '/api/ward/templates' && req.method === 'GET') {
    wardController.getTemplates(req, res);
    return true;
  }

  if (pathname === '/api/ward/reset-default' && req.method === 'POST') {
    await wardController.resetDefault(req, res);
    return true;
  }

  // Empirical Anchor Calibration Endpoints
  if (pathname === '/api/ward/calibration/start' && req.method === 'POST') {
    await wardController.startCalibration(req, res, body);
    return true;
  }

  if (pathname === '/api/ward/calibration/status' && req.method === 'GET') {
    await wardController.getCalibrationStatus(req, res);
    return true;
  }

  if (pathname === '/api/ward/calibration/from-lidar' && req.method === 'GET') {
    await wardController.getLidarCalibration(req, res, parsedUrl);
    return true;
  }

  if (pathname === '/api/ward/calibration/apply' && req.method === 'POST') {
    await wardController.applyCalibration(req, res, body);
    return true;
  }

  if (pathname === '/api/ward/calibration/reset' && req.method === 'POST') {
    await wardController.resetCalibration(req, res, body);
    return true;
  }

  return false;
}

module.exports = {
  handleWardRoutes
};
