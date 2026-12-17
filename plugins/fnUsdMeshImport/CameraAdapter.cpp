//
// Copyright(c) 2026 The Foundry Visionmongers Ltd. All Rights Reserved.
//

#include "CameraAdapter.h"
#include "CameraData.h"

#include <pxr/usd/usd/stage.h>
#include <pxr/usd/usd/primRange.h>
#include <pxr/usd/usdGeom/camera.h>
#include <pxr/base/tf/stringUtils.h>

#include <cmath>
#include <cstdlib>

PXR_NAMESPACE_USING_DIRECTIVE

namespace
{
    UsdStageRefPtr openUsdStage(const char* fileName, std::string& errorMsg)
    {
        UsdStageRefPtr stage = UsdStage::Open(fileName);
        if (!stage)
        {
            errorMsg = "Failed to open USD file: ";
            errorMsg += fileName;
        }
        return stage;
    }

    std::string getStringOption(const MriCameraReaderHostV1* cameraHost, MriCameraHandle cameraHandle, const char* name)
    {
        MriAttributeValue value{};
        if (cameraHost->getAttribute(cameraHandle, name, &value) != MRI_UPR_SUCCEEDED
            || value.m_Type != MRI_ATTR_STRING || !value.m_pString)
        {
            return std::string();
        }
        return TfStringTrim(value.m_pString);
    }

    /// Reads a  load option. Leaves the value untouched when the option isn't set.
    /// Returns false if the option is set but isn't a whole number.
    bool getIntOption(const MriCameraReaderHostV1* cameraHost, MriCameraHandle cameraHandle, const char* name, int& valueOut)
    {
        MriAttributeValue value{};
        if (cameraHost->getAttribute(cameraHandle, name, &value) != MRI_UPR_SUCCEEDED)
        {
            return true;
        }
        if (value.m_Type == MRI_ATTR_INT)
        {
            valueOut = value.m_Int;
            return true;
        }
        if (value.m_Type == MRI_ATTR_DOUBLE)
        {
            valueOut = static_cast<int>(value.m_Double);
            return true;
        }
        if (value.m_Type != MRI_ATTR_STRING || !value.m_pString)
        {
            return true;
        }

        const std::string text = TfStringTrim(value.m_pString);
        if (text.empty())
        {
            return true;
        }
        char* end = nullptr;
        const long parsed = std::strtol(text.c_str(), &end, 10);
        if (*end != '\0')
        {
            return false;
        }
        valueOut = static_cast<int>(parsed);
        return true;
    }
}

MriCameraPluginResult CameraAdapter::LoadFromFile(
    MriCameraHandle cameraHandle,
    const char* fileName,
    const MriCameraReaderHostV1* cameraHost,
    std::string& messagesOut)
{
    if (!fileName || !cameraHost)
    {
        messagesOut = "Invalid parameters";
        return MRI_CAM_INVALID_POINTER;
    }

    // Open USD stage
    UsdStageRefPtr stage = openUsdStage(fileName, messagesOut);
    if (!stage)
    {
        return MRI_CAM_FILE_OPEN_FAILED;
    }

    // A "CameraPath=..." load option picks one camera, since each load call can only create a single camera
    UsdPrim cameraPrim;
    const std::string cameraPath = getStringOption(cameraHost, cameraHandle, "CameraPath");

    if (!cameraPath.empty())
    {
        // Falling back to another camera here would silently load the wrong one
        if (SdfPath::IsValidPathString(cameraPath))
        {
            cameraPrim = stage->GetPrimAtPath(SdfPath(cameraPath));
        }
        if (!cameraPrim || !CameraData::IsValidNode(cameraPrim))
        {
            messagesOut = "No camera found at path: " + cameraPath;
            return MRI_CAM_FAILED;
        }
    }
    else
    {
        for (const UsdPrim& prim : stage->Traverse())
        {
            if (CameraData::IsValidNode(prim))
            {
                cameraPrim = prim;
                break;
            }
        }
    }

    if (!cameraPrim)
    {
        messagesOut = "No camera found in USD file";
        return MRI_CAM_FAILED;
    }

    // "StartFrame=..." and "EndFrame=..."
    // Round inwards so a fractional range like 983.75-1146.5 doesn't add a frame outside the samples
    int startFrame = static_cast<int>(std::ceil(stage->GetStartTimeCode()));
    int endFrame = static_cast<int>(std::floor(stage->GetEndTimeCode()));
    // "FrameOffset=..." shifts the keys along Mari's timeline, like Mari's own Alembic import
    int frameOffset = 0;
    if (!getIntOption(cameraHost, cameraHandle, "StartFrame", startFrame)
        || !getIntOption(cameraHost, cameraHandle, "EndFrame", endFrame)
        || !getIntOption(cameraHost, cameraHandle, "FrameOffset", frameOffset))
    {
        messagesOut = "StartFrame, EndFrame and FrameOffset must be whole numbers";
        return MRI_CAM_FAILED;
    }
    if (endFrame < startFrame)
    {
        messagesOut = TfStringPrintf("EndFrame %d is before StartFrame %d", endFrame, startFrame);
        return MRI_CAM_FAILED;
    }
    if (startFrame + frameOffset < 0)
    {
        messagesOut = TfStringPrintf("First frame %d is negative. Mari cameras can't have negative frames",
            startFrame + frameOffset);
        return MRI_CAM_FAILED;
    }

    const CameraData firstFrameData(cameraPrim, UsdTimeCode(startFrame));
    const MriCameraType cameraType = (firstFrameData.GetProjection() == UsdGeomTokens->orthographic)
        ? MRI_CAM_ORTHO
        : MRI_CAM_PERSPECTIVE;
    if (cameraHost->createCamera(cameraHandle, cameraType, firstFrameData.GetName().c_str()) != MRI_CAM_SUCCEEDED)
    {
        messagesOut = "Failed to create camera from USD data";
        return MRI_CAM_FAILED;
    }

    // Mari only keeps positions whose frames run on from frame 0 without gaps.
    // Holding the first frame from frame 0 up to the camera's start keeps the later ones.
    const int firstKey = startFrame + frameOffset;
    if (firstKey > 0)
    {
        if (!AdaptCameraData(firstFrameData, 0, cameraHandle, cameraHost))
        {
            messagesOut = "Failed to set camera data for frame 0";
            return MRI_CAM_FAILED;
        }
        const GfVec3f firstPosition = firstFrameData.GetPosition();
        for (int frame = 1; frame < firstKey; ++frame)
        {
            cameraHost->setTranslation(cameraHandle, frame, firstPosition[0], firstPosition[1], firstPosition[2]);
        }
    }

    // Keys keep their USD frame numbers so the camera lines up with the file's timeline
    for (int frame = startFrame; frame <= endFrame; ++frame)
    {
        const CameraData cameraData(cameraPrim, UsdTimeCode(frame));
        if (!AdaptCameraData(cameraData, frame + frameOffset, cameraHandle, cameraHost))
        {
            messagesOut = TfStringPrintf("Failed to set camera data for frame %d", frame);
            return MRI_CAM_FAILED;
        }
    }

    // Set custom attributes
    MriAttributeValue attrValue;

    attrValue.m_Type = MRI_ATTR_DOUBLE;
    attrValue.m_Double = firstFrameData.GetFocalLength();
    cameraHost->setAttribute(cameraHandle, "USD_focalLength", &attrValue);

    attrValue.m_Double = firstFrameData.GetHorizontalAperture();
    cameraHost->setAttribute(cameraHandle, "USD_horizontalAperture", &attrValue);

    attrValue.m_Double = firstFrameData.GetVerticalAperture();
    cameraHost->setAttribute(cameraHandle, "USD_verticalAperture", &attrValue);

    cameraHost->trace("[UsdCameraPlugin] Loaded camera %s, frames %d-%d, offset %d\n",
        cameraPrim.GetPath().GetText(), startFrame, endFrame, frameOffset);
    messagesOut = TfStringPrintf("Successfully loaded camera: %s (frames %d-%d)",
        cameraPrim.GetName().GetText(), startFrame, endFrame);
    return MRI_CAM_SUCCEEDED;
}

MriCameraPluginResult CameraAdapter::GetFrameRange(
    const char* fileName,
    int* startFrame,
    int* endFrame,
    std::string& messagesOut)
{
    if (!fileName || !startFrame || !endFrame)
    {
        return MRI_CAM_INVALID_POINTER;
    }

    // Open USD stage
    UsdStageRefPtr stage = openUsdStage(fileName, messagesOut);
    if (!stage)
    {
        return MRI_CAM_FILE_OPEN_FAILED;
    }

    // Get time code range from stage
    double startTimeCode = stage->GetStartTimeCode();
    double endTimeCode = stage->GetEndTimeCode();

    *startFrame = static_cast<int>(std::ceil(startTimeCode));
    *endFrame = static_cast<int>(std::floor(endTimeCode));

    return MRI_CAM_SUCCEEDED;
}

bool CameraAdapter::AdaptCameraData(
    const CameraData& cameraData,
    int frame,
    MriCameraHandle cameraHandle,
    const MriCameraReaderHostV1* cameraHost)
{
    GfVec3f position = cameraData.GetPosition();

    // Set look at vector (forward direction)
    GfVec3f forward = cameraData.GetForward();
    GfVec3f lookAt = position + forward; // Camera position + forward vector
    if (cameraHost->setLookAt(cameraHandle, frame, lookAt[0], lookAt[1], lookAt[2]) != MRI_CAM_SUCCEEDED)
    {
        return false;
    }

    // Set up vector
    GfVec3f up = cameraData.GetUp();
    if (cameraHost->setUp(cameraHandle, frame, up[0], up[1], up[2]) != MRI_CAM_SUCCEEDED)
    {
        return false;
    }

    // Set after the look-at and up vectors, in case setting those resets the position
    if (cameraHost->setTranslation(cameraHandle, frame, position[0], position[1], position[2]) != MRI_CAM_SUCCEEDED)
    {
        return false;
    }

    // Set field of view
    float fovX = cameraData.GetFovX();
    float fovY = cameraData.GetFovY();
    if (cameraHost->setFov(cameraHandle, frame, fovX, fovY) != MRI_CAM_SUCCEEDED)
    {
        return false;
    }

    // Set clipping planes
    GfVec2f clippingRange = cameraData.GetClippingRange();
    if (cameraHost->setNear(cameraHandle, frame, clippingRange[0]) != MRI_CAM_SUCCEEDED)
    {
        return false;
    }
    if (cameraHost->setFar(cameraHandle, frame, clippingRange[1]) != MRI_CAM_SUCCEEDED)
    {
        return false;
    }

    return true;
}
