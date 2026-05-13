#version 460

layout(location = 0) in vec2 inUv;
layout(location = 0) out vec4 outColor;
layout(location = 1) out vec4 outGuide;

struct GpuChunk {
    ivec4 coordAndResolution;
    uvec4 octreeData;
};

struct GpuDirectionalLight {
    vec4 directionAndIntensity;
    vec4 color;
};

struct GpuPointLight {
    vec4 positionAndRange;
    vec4 colorAndIntensity;
};

struct GpuAreaLight {
    vec4 centerAndIntensity;
    vec4 rightExtentAndDoubleSided;
    vec4 upExtent;
    vec4 color;
};

layout(set = 0, binding = 0, std430) readonly buffer ChunkBuffer {
    GpuChunk chunks[];
};

layout(set = 0, binding = 1, std430) readonly buffer OctreeNodeBuffer {
    uint octreeNodes[];
};

layout(set = 0, binding = 2, std430) readonly buffer ChunkLookupBuffer {
    uint chunkLookup[];
};

layout(set = 0, binding = 3, std430) readonly buffer LightBuffer {
    uvec4 counts;
    GpuDirectionalLight sun;
    GpuPointLight pointLights[8];
    GpuAreaLight areaLights[8];
} lights;

struct GpuAtmosphereParameters {
    vec4 planetAndScaleHeights;
    vec4 coefficients;
    vec4 waterParameters;
    vec4 waterAbsorption;
    vec4 waterReflectionTint;
    vec4 waterTransmissionTint;
    vec4 waterLightingParameters;
    vec4 betaRayleigh;
    vec4 betaMie;
    vec4 betaOzone;
    vec4 ozoneParameters;
    vec4 sunDiscParameters;
    uvec4 controls;
};

layout(set = 0, binding = 4, std430) readonly buffer AtmosphereBuffer {
    GpuAtmosphereParameters parameters;
} atmosphere;

layout(push_constant) uniform PushConstants {
    vec4 sceneMin;
    vec4 sceneMax;
    vec4 frameData;
    vec4 cameraPosition;
    vec4 cameraForward;
    uvec4 settings;
    ivec4 chunkGridOrigin;
    uvec4 chunkGridSize;
} pc;

const float kRayEpsilon = 0.001;
const float kChunkSize = 32.0;
const vec3 kWorldUp = vec3(0.0, 1.0, 0.0);
const float kInvPi = 0.31830988618;
const float kEpsilon = 1e-6;
const float kFarDistance = 1e20;
const float kPi = 3.14159265359;

const uint kMaterialAir = 0u;
const uint kMaterialGrass = 1u;
const uint kMaterialStone = 2u;
const uint kMaterialDirt = 3u;
const uint kMaterialSand = 4u;
const uint kMaterialSnow = 5u;
const uint kMaterialForest = 6u;
const uint kMaterialWater = 7u;
const uint kPackedNodeWordCount = 9u;
const uint kInvalidChildIndex = 0xffffffffu;
const int kMaxOctreeStackEntries = 64;

struct Ray {
    vec3 origin;
    vec3 direction;
};

struct Hit {
    bool found;
    float t;
    vec3 position;
    vec3 normal;
    vec3 albedo;
    uint materialId;
    bool lodApproximation;
};

uint hash(uint state)
{
    state ^= 2747636419u;
    state *= 2654435769u;
    state ^= state >> 16;
    state *= 2654435769u;
    state ^= state >> 16;
    state *= 2654435769u;
    return state;
}

float randomFloat(inout uint state)
{
    state = hash(state);
    return float(state) / 4294967296.0;
}

vec3 sampleCosineHemisphere(vec3 normal, inout uint rngState)
{
    const float u1 = randomFloat(rngState);
    const float u2 = randomFloat(rngState);
    const float radius = sqrt(u1);
    const float theta = 6.28318530718 * u2;

    const vec3 tangent = normalize(cross(
        abs(normal.y) > 0.999
            ? vec3(0.0, 0.0, 1.0)
            : vec3(0.0, 1.0, 0.0),
        normal));
    const vec3 bitangent = normalize(cross(normal, tangent));

    const vec3 localDirection = vec3(
        radius * cos(theta),
        sqrt(max(0.0, 1.0 - u1)),
        radius * sin(theta));

    return
        tangent * localDirection.x +
        normal * localDirection.y +
        bitangent * localDirection.z;
}

float directLightingSampleProbability(uint bounce)
{
    if (bounce == 0u) {
        return 1.0;
    }

    if (bounce == 1u) {
        return 0.5;
    }

    return 0.25;
}

vec3 lambertianBrdf(vec3 albedo)
{
    return albedo * kInvPi;
}

bool isWaterMaterial(uint materialId)
{
    return materialId == kMaterialWater;
}

bool isOpaqueMaterial(uint materialId)
{
    return materialId != kMaterialAir && !isWaterMaterial(materialId);
}

float waterSurfaceRoughness()
{
    return clamp(atmosphere.parameters.waterParameters.x, 0.0, 1.0);
}

float waterDiffuseWeight()
{
    return clamp(atmosphere.parameters.waterParameters.y, 0.0, 1.0);
}

float waterRefractiveIndex()
{
    return max(atmosphere.parameters.waterParameters.z, 1.0);
}

uint waterMaxInterfaceEvents()
{
    return min(max(uint(round(atmosphere.parameters.waterParameters.w)), 1u), 2u);
}

vec3 waterAbsorptionCoefficients()
{
    const float absorptionScale = clamp(atmosphere.parameters.waterAbsorption.w, 0.0, 4.0);
    return max(atmosphere.parameters.waterAbsorption.xyz, vec3(0.0)) * absorptionScale;
}

vec3 waterReflectionTint()
{
    return max(atmosphere.parameters.waterReflectionTint.xyz, vec3(0.0));
}

vec3 waterTransmissionTint()
{
    return max(atmosphere.parameters.waterTransmissionTint.xyz, vec3(0.0));
}

float waterUnderwaterLightBoost()
{
    return max(atmosphere.parameters.waterLightingParameters.x, 0.0);
}

float waterCausticStrength()
{
    return max(atmosphere.parameters.waterLightingParameters.y, 0.0);
}

float waterCausticScale()
{
    return max(atmosphere.parameters.waterLightingParameters.z, 0.0);
}

float waterCausticSharpness()
{
    return max(atmosphere.parameters.waterLightingParameters.w, 1.0);
}

vec3 skyBaseColor(vec3 direction);
vec3 sunDiscColor(vec3 direction);
vec3 renderAtmosphereSunDisc(vec3 viewDirection, vec3 transmittance);
bool atmosphereEnabled();
vec3 sunDirection();

vec3 environmentRadiance(vec3 direction)
{
    vec3 radiance = skyBaseColor(direction) + sunDiscColor(direction);
    if (atmosphereEnabled()) {
        radiance += renderAtmosphereSunDisc(direction, vec3(1.0));
    }

    return radiance;
}

vec3 underwaterSunDirection(vec3 waterSurfaceNormal)
{
    vec3 interfaceNormal = normalize(abs(waterSurfaceNormal.y) > 0.25 ? waterSurfaceNormal : kWorldUp);
    if (interfaceNormal.y < 0.0) {
        interfaceNormal = -interfaceNormal;
    }

    const vec3 refractedIncoming = refract(-sunDirection(), interfaceNormal, 1.0 / waterRefractiveIndex());
    if (dot(refractedIncoming, refractedIncoming) <= 0.0) {
        return sunDirection();
    }

    return normalize(-refractedIncoming);
}

float waterCausticApproximation(vec3 position, vec3 waterSurfaceNormal, vec3 lightDirection)
{
    const float strength = waterCausticStrength();
    if (strength <= 0.0) {
        return 1.0;
    }

    const vec3 interfaceNormal = normalize(abs(waterSurfaceNormal.y) > 0.25 ? waterSurfaceNormal : kWorldUp);
    const float incidence = max(dot(interfaceNormal, sunDirection()), 0.0);
    const vec2 uv = (position.xz + lightDirection.xz * position.y * 0.35) * waterCausticScale();
    const float waveA = sin(uv.x * 1.9 + uv.y * 1.3);
    const float waveB = sin(uv.x * 2.7 - uv.y * 1.6 + 1.4);
    const float waveC = sin((uv.x + uv.y) * 3.1 - 0.7);
    const float pattern = clamp(0.5 + 0.25 * waveA + 0.15 * waveB + 0.10 * waveC, 0.0, 1.0);
    const float focusedPattern = pow(pattern, waterCausticSharpness());
    return 1.0 + strength * focusedPattern * clamp(1.0 - incidence * 0.75, 0.0, 1.0);
}

vec3 materialDiffuseBrdf(Hit hit)
{
    const float diffuseWeight = isWaterMaterial(hit.materialId) ? waterDiffuseWeight() : 1.0;
    return lambertianBrdf(hit.albedo * diffuseWeight);
}

vec3 sampleGlossyReflection(vec3 reflectedDirection, vec3 normal, float roughness, inout uint rngState)
{
    const vec3 diffuseDirection = sampleCosineHemisphere(normal, rngState);
    const float blend = clamp(roughness * roughness, 0.0, 1.0);
    return normalize(mix(reflectedDirection, diffuseDirection, blend));
}

vec3 waterSurfaceNormal(vec3 geometricNormal, vec3 incomingDirection)
{
    return dot(incomingDirection, geometricNormal) < 0.0 ? geometricNormal : -geometricNormal;
}

float dielectricFresnel(float cosTheta, float etaIncident, float etaTransmitted)
{
    const float reflectance = (etaIncident - etaTransmitted) / (etaIncident + etaTransmitted);
    const float baseReflectance = reflectance * reflectance;
    return baseReflectance + (1.0 - baseReflectance) * pow(1.0 - cosTheta, 5.0);
}

vec3 waterSpecularThroughput(vec3 albedo)
{
    return waterReflectionTint();
}

vec3 waterTransmissionThroughput(vec3 albedo)
{
    return waterTransmissionTint();
}

vec3 waterVolumeTransmittance(float distance)
{
    return exp(-waterAbsorptionCoefficients() * max(distance, 0.0));
}

uint sampleSceneMaterial(vec3 position);

vec3 interfaceTransmissionOffset(Hit hit, vec3 rayDirection)
{
    const float offsetSign = dot(rayDirection, hit.normal) >= 0.0 ? 1.0 : -1.0;
    return hit.normal * offsetSign * (kRayEpsilon * 2.0);
}

uint transmittedMaterialAtInterface(Hit hit, vec3 rayDirection)
{
    if (hit.lodApproximation) {
        return hit.materialId;
    }

    return sampleSceneMaterial(hit.position + interfaceTransmissionOffset(hit, rayDirection));
}

float powerHeuristic(float pdfA, float pdfB)
{
    const float a2 = pdfA * pdfA;
    const float b2 = pdfB * pdfB;
    const float sum = a2 + b2;
    return sum > 0.0 ? a2 / sum : 0.0;
}

vec3 sunDirection()
{
    return normalize(lights.sun.directionAndIntensity.xyz);
}

vec3 sunColor()
{
    return lights.sun.color.xyz;
}

float sunIntensity()
{
    return lights.sun.directionAndIntensity.w;
}

bool atmosphereEnabled()
{
    return atmosphere.parameters.controls.x != 0u;
}

int atmosphereViewSampleCount()
{
    return int(max(atmosphere.parameters.controls.y, 1u));
}

int atmosphereLightSampleCount()
{
    return int(max(atmosphere.parameters.controls.z, 1u));
}

float atmosphereEarthRadius()
{
    return max(atmosphere.parameters.planetAndScaleHeights.x, 1.0);
}

float atmosphereThickness()
{
    return max(atmosphere.parameters.planetAndScaleHeights.y, 1.0);
}

float atmosphereRayleighScale()
{
    return max(atmosphere.parameters.planetAndScaleHeights.z, 1.0);
}

float atmosphereMieScale()
{
    return max(atmosphere.parameters.planetAndScaleHeights.w, 1.0);
}

vec3 atmosphereEarthOrigin()
{
    return vec3(0.0, -atmosphereEarthRadius(), 0.0);
}

float atmosphereOuterRadius()
{
    return atmosphereEarthRadius() + atmosphereThickness();
}

float atmosphereRayleighCoefficient()
{
    return atmosphere.parameters.coefficients.x;
}

float atmosphereMieCoefficient()
{
    return atmosphere.parameters.coefficients.y;
}

float atmosphereOzoneCoefficient()
{
    return atmosphere.parameters.coefficients.z;
}

float atmosphereDensityScale()
{
    return atmosphere.parameters.coefficients.w;
}

vec3 atmosphereBetaRayleigh()
{
    return atmosphere.parameters.betaRayleigh.xyz;
}

vec3 atmosphereBetaMie()
{
    return atmosphere.parameters.betaMie.xyz;
}

vec3 atmosphereBetaOzone()
{
    return atmosphere.parameters.betaOzone.xyz;
}

float atmosphereOzoneCenterAltitude()
{
    return max(atmosphere.parameters.ozoneParameters.x, 0.0);
}

float atmosphereOzoneHalfWidth()
{
    return max(atmosphere.parameters.ozoneParameters.y, 1.0);
}

float atmosphereLightExposure()
{
    return max(atmosphere.parameters.ozoneParameters.z, 0.0);
}

float atmosphereMieGFactor()
{
    return clamp(atmosphere.parameters.ozoneParameters.w, 0.0, 0.9381);
}

float atmosphereSunDiscAngularSize()
{
    return max(atmosphere.parameters.sunDiscParameters.x, 0.0001);
}

float atmosphereSunDiscSoftness()
{
    return max(atmosphere.parameters.sunDiscParameters.y, 0.0);
}

float atmosphereSunDiscBrightness()
{
    return max(atmosphere.parameters.sunDiscParameters.z, 0.0);
}

vec2 intersectSphere(vec3 origin, vec3 direction, vec3 center, float radius)
{
    origin -= center;
    float termA = dot(direction, direction);
    float termB = 2.0 * dot(origin, direction);
    float termC = dot(origin, origin) - radius * radius;
    float discriminant = termB * termB - 4.0 * termA * termC;
    if (discriminant < 0.0) {
        return vec2(-1.0);
    }

    float rootDiscriminant = sqrt(discriminant);
    return vec2(-termB - rootDiscriminant, -termB + rootDiscriminant) / (2.0 * termA);
}

float nearestPositiveIntersection(vec2 intersections)
{
    if (intersections.x > kEpsilon) {
        return intersections.x;
    }
    if (intersections.y > kEpsilon) {
        return intersections.y;
    }

    return -1.0;
}

vec2 intersectAtmosphereShell(vec3 origin, vec3 direction)
{
    return intersectSphere(origin, direction, atmosphereEarthOrigin(), atmosphereOuterRadius());
}

vec2 intersectPlanet(vec3 origin, vec3 direction)
{
    return intersectSphere(origin, direction, atmosphereEarthOrigin(), atmosphereEarthRadius());
}

bool atmosphereSegmentBounds(vec3 origin, vec3 direction, float maxDistance, out float segmentStart, out float segmentEnd)
{
    segmentStart = 0.0;
    segmentEnd = maxDistance;

    vec2 shellBounds = intersectAtmosphereShell(origin, direction);
    if (shellBounds.x < 0.0 && shellBounds.y < 0.0) {
        return false;
    }

    if (shellBounds.x > 0.0) {
        segmentStart = max(segmentStart, shellBounds.x);
    }
    if (shellBounds.y > 0.0) {
        segmentEnd = min(segmentEnd, shellBounds.y);
    }

    float planetDistance = nearestPositiveIntersection(intersectPlanet(origin, direction));
    if (planetDistance > 0.0) {
        segmentEnd = min(segmentEnd, planetDistance);
    }

    return segmentEnd > segmentStart + kEpsilon;
}

float atmosphereAltitude(vec3 worldPosition)
{
    return distance(worldPosition, atmosphereEarthOrigin()) - atmosphereEarthRadius();
}

float rayleighDensity(float altitude)
{
    return exp(-max(0.0, altitude) / atmosphereRayleighScale());
}

float mieDensity(float altitude)
{
    return exp(-max(0.0, altitude) / atmosphereMieScale());
}

float ozoneDensity(float altitude)
{
    return max(
        0.0,
        1.0 - abs(altitude - atmosphereOzoneCenterAltitude()) / atmosphereOzoneHalfWidth());
}

vec3 atmosphereDensities(float altitude)
{
    return vec3(rayleighDensity(altitude), mieDensity(altitude), ozoneDensity(altitude));
}

float scatteringPhaseRayleigh(float mu)
{
    return 3.0 * (1.0 + mu * mu) / (16.0 * kPi);
}

float scatteringPhaseMie(float mu, float gFactor)
{
    float clampedG = min(gFactor, 0.9381);
    float k = 1.55 * clampedG - 0.55 * clampedG * clampedG * clampedG;
    float kMu = k * mu;
    return (1.0 - k * k) / ((4.0 * kPi) * (1.0 - kMu) * (1.0 - kMu));
}

vec3 computeAtmosphereExtinction(vec3 opticalDepth)
{
    return exp(-(
        opticalDepth.x * atmosphereBetaRayleigh() * atmosphereRayleighCoefficient() +
        opticalDepth.y * atmosphereBetaMie() * atmosphereMieCoefficient() * 1.1 +
        opticalDepth.z * atmosphereBetaOzone() * atmosphereOzoneCoefficient()) *
        atmosphereDensityScale());
}

bool sunOccludedByPlanet(vec3 origin)
{
    return nearestPositiveIntersection(intersectPlanet(origin, sunDirection())) > 0.0;
}

vec3 calculateAtmosphereOpticalDepth(vec3 origin, vec3 direction)
{
    float segmentStart = 0.0;
    float segmentEnd = 0.0;
    if (!atmosphereSegmentBounds(origin, direction, kFarDistance, segmentStart, segmentEnd)) {
        return vec3(0.0);
    }

    int stepCount = atmosphereLightSampleCount();
    float stepLength = (segmentEnd - segmentStart) / float(stepCount);
    vec3 opticalDepth = vec3(0.0);

    for (int stepIndex = 0; stepIndex < stepCount; ++stepIndex) {
        float sampleDistance = segmentStart + (float(stepIndex) + 0.5) * stepLength;
        vec3 samplePosition = origin + direction * sampleDistance;
        opticalDepth += atmosphereDensities(atmosphereAltitude(samplePosition)) * stepLength;
    }

    return opticalDepth;
}

vec3 computeAtmosphereTransmittance(vec3 origin, vec3 direction)
{
    if (!atmosphereEnabled()) {
        return vec3(1.0);
    }

    if (sunOccludedByPlanet(origin) && dot(direction, sunDirection()) > 0.9999) {
        return vec3(0.0);
    }

    return computeAtmosphereExtinction(calculateAtmosphereOpticalDepth(origin, direction));
}

vec3 marchAtmosphereScattering(
    vec3 origin,
    vec3 direction,
    float marchDistance,
    vec3 lightTint,
    out vec3 totalTransmittance)
{
    totalTransmittance = vec3(1.0);
    if (!atmosphereEnabled()) {
        return vec3(0.0);
    }

    float segmentStart = 0.0;
    float segmentEnd = 0.0;
    if (!atmosphereSegmentBounds(origin, direction, marchDistance, segmentStart, segmentEnd)) {
        return vec3(0.0);
    }

    vec3 marchOrigin = origin + direction * segmentStart;
    float effectiveDistance = segmentEnd - segmentStart;
    float viewAltitude = atmosphereAltitude(marchOrigin);
    float stepDistribution =
        1.0 + clamp(1.0 - viewAltitude / atmosphereThickness(), 0.0, 1.0) * 8.0;
    float phaseAngle = dot(direction, sunDirection());
    float rayleighPhase = scatteringPhaseRayleigh(phaseAngle);
    float miePhase = scatteringPhaseMie(phaseAngle, atmosphereMieGFactor());
    int stepCount = atmosphereViewSampleCount();

    vec3 accumulatedDepth = vec3(0.0);
    vec3 rayleighScatter = vec3(0.0);
    vec3 mieScatter = vec3(0.0);
    float lastDistance = 0.0;

    for (int stepIndex = 0; stepIndex < stepCount; ++stepIndex) {
        float segmentFraction = float(stepIndex + 1) / float(stepCount);
        float currentDistance = pow(segmentFraction, stepDistribution) * effectiveDistance;
        float deltaDistance = currentDistance - lastDistance;
        float sampleDistance = 0.5 * (lastDistance + currentDistance);
        vec3 samplePosition = marchOrigin + direction * sampleDistance;
        vec3 sampleDensity = atmosphereDensities(atmosphereAltitude(samplePosition));

        accumulatedDepth += sampleDensity * deltaDistance;
        vec3 viewExtinction = computeAtmosphereExtinction(accumulatedDepth);

        vec3 lightExtinction = vec3(0.0);
        if (!sunOccludedByPlanet(samplePosition)) {
            lightExtinction = computeAtmosphereExtinction(
                calculateAtmosphereOpticalDepth(samplePosition, sunDirection()));
        }

        rayleighScatter +=
            viewExtinction * lightExtinction * rayleighPhase * sampleDensity.x * deltaDistance;
        mieScatter += viewExtinction * lightExtinction * miePhase * sampleDensity.y * deltaDistance;
        lastDistance = currentDistance;
    }

    totalTransmittance = computeAtmosphereExtinction(accumulatedDepth);
    return (
        rayleighScatter * atmosphereBetaRayleigh() * atmosphereRayleighCoefficient() +
        mieScatter * atmosphereBetaMie() * atmosphereMieCoefficient()) *
        lightTint * atmosphereLightExposure();
}

float renderSunDiscMask(vec3 viewDirection, vec3 sunDirectionValue, float angularSize)
{
    float angleDot = dot(viewDirection, sunDirectionValue);
    float innerEdge = cos(angularSize * (1.0 - atmosphereSunDiscSoftness()));
    float outerEdge = cos(angularSize * (1.0 + atmosphereSunDiscSoftness()));
    return smoothstep(outerEdge, innerEdge, angleDot);
}

vec3 renderAtmosphereSunDisc(vec3 viewDirection, vec3 transmittance)
{
    if (!atmosphereEnabled()) {
        return vec3(0.0);
    }

    float sunMask = renderSunDiscMask(viewDirection, sunDirection(), atmosphereSunDiscAngularSize());
    return sunColor() * sunIntensity() * transmittance * sunMask * atmosphereSunDiscBrightness();
}

vec3 skyBaseColor(vec3 direction)
{
    const float horizon = clamp(direction.y * 0.5 + 0.5, 0.0, 1.0);
    return mix(vec3(0.68, 0.77, 0.92), vec3(0.15, 0.30, 0.58), horizon);
}

vec3 sunDiscColor(vec3 direction)
{
    const float sunAmount = pow(max(dot(direction, sunDirection()), 0.0), 256.0);
    return sunColor() * sunIntensity() * sunAmount;
}

vec3 materialAlbedo(uint materialId)
{
    if (materialId == kMaterialGrass) {
        return vec3(0.26, 0.62, 0.23);
    }

    if (materialId == kMaterialDirt) {
        return vec3(0.47, 0.32, 0.19);
    }

    if (materialId == kMaterialSand) {
        return vec3(0.78, 0.71, 0.52);
    }

    if (materialId == kMaterialSnow) {
        return vec3(0.90, 0.93, 0.96);
    }

    if (materialId == kMaterialForest) {
        return vec3(0.16, 0.36, 0.12);
    }

    if (materialId == kMaterialWater) {
        return vec3(0.08, 0.22, 0.36);
    }

    if (materialId == kMaterialStone) {
        return vec3(0.52, 0.52, 0.56);
    }

    return vec3(0.0);
}

uint lookupChunkIndex(ivec3 chunkCoord)
{
    const ivec3 relativeChunkCoord = chunkCoord - pc.chunkGridOrigin.xyz;

    if (any(lessThan(relativeChunkCoord, ivec3(0))) ||
        any(greaterThanEqual(relativeChunkCoord, ivec3(pc.chunkGridSize.xyz)))) {
        return 0u;
    }

    const uint lookupIndex =
        uint(relativeChunkCoord.x) +
        uint(relativeChunkCoord.y) * pc.chunkGridSize.x +
        uint(relativeChunkCoord.z) * pc.chunkGridSize.x * pc.chunkGridSize.y;
    return chunkLookup[lookupIndex];
}

uint nodeWord(uint nodeIndex, uint wordIndex)
{
    return octreeNodes[nodeIndex * kPackedNodeWordCount + wordIndex];
}

uint nodeMetadata(uint nodeIndex)
{
    return nodeWord(nodeIndex, 8u);
}

bool nodeIsLeaf(uint nodeIndex)
{
    return ((nodeMetadata(nodeIndex) >> 8u) & 1u) != 0u;
}

uint nodeChildMask(uint nodeIndex)
{
    return nodeMetadata(nodeIndex) & 0xffu;
}

uint nodeMaterialId(uint nodeIndex)
{
    return (nodeMetadata(nodeIndex) >> 16u) & 0xffu;
}

uint nodeChildIndex(uint nodeIndex, uint childIndex)
{
    return nodeWord(nodeIndex, childIndex);
}

float lodFactor()
{
    return max(pc.cameraPosition.w, 0.0);
}

// Walks down the first occupied child of an interior node until a leaf is found
// and returns its material albedo. Used when distance-based LOD stops further
// descent at an occupied interior node.
vec3 approximateNodeAlbedo(uint nodeIndex, uint chunkBaseIndex)
{
    uint current = nodeIndex;
    for (int depth = 0; depth < kMaxOctreeStackEntries; ++depth) {
        if (nodeIsLeaf(current)) {
            return materialAlbedo(nodeMaterialId(current));
        }

        const uint mask = nodeChildMask(current);
        if (mask == 0u) {
            break;
        }

        bool descended = false;
        for (uint childIndex = 0u; childIndex < 8u; ++childIndex) {
            if ((mask & (1u << childIndex)) == 0u) {
                continue;
            }

            const uint childNodeIndex = nodeChildIndex(current, childIndex);
            if (childNodeIndex == kInvalidChildIndex) {
                continue;
            }

            current = chunkBaseIndex + childNodeIndex;
            descended = true;
            break;
        }

        if (!descended) {
            break;
        }
    }

    return vec3(0.5);
}

int floorDivInt(int value, int divisor)
{
    return value >= 0 ? value / divisor : -(((-value - 1) / divisor) + 1);
}

int positiveModInt(int value, int divisor)
{
    const int remainder = value % divisor;
    return remainder < 0 ? remainder + divisor : remainder;
}

int chunkResolution()
{
    return pc.chunkGridSize.w > 0u ? int(pc.chunkGridSize.w) : int(kChunkSize);
}

bool hasSceneChunks()
{
    return all(greaterThan(pc.chunkGridSize.xyz, uvec3(0u)));
}

uint sampleChunkMaterialAtPoint(GpuChunk chunk, vec3 position)
{
    if (chunk.octreeData.y == 0u) {
        return kMaterialAir;
    }

    const float chunkExtent = float(chunk.coordAndResolution.w);
    vec3 nodeMin = vec3(chunk.coordAndResolution.xyz) * chunkExtent;
    const vec3 chunkMax = nodeMin + vec3(chunkExtent);
    if (any(lessThan(position, nodeMin)) || any(greaterThanEqual(position, chunkMax))) {
        return kMaterialAir;
    }

    uint nodeIndex = chunk.octreeData.x + chunk.octreeData.y - 1u;
    float nodeExtent = chunkExtent;
    for (int depth = 0; depth < kMaxOctreeStackEntries; ++depth) {
        if (nodeIsLeaf(nodeIndex)) {
            return nodeMaterialId(nodeIndex);
        }

        const float childExtent = nodeExtent * 0.5;
        uint childIndex = 0u;
        if (position.x >= nodeMin.x + childExtent) {
            childIndex |= 1u;
            nodeMin.x += childExtent;
        }
        if (position.y >= nodeMin.y + childExtent) {
            childIndex |= 2u;
            nodeMin.y += childExtent;
        }
        if (position.z >= nodeMin.z + childExtent) {
            childIndex |= 4u;
            nodeMin.z += childExtent;
        }

        const uint childMask = nodeChildMask(nodeIndex);
        if ((childMask & (1u << childIndex)) == 0u) {
            return kMaterialAir;
        }

        const uint childNodeIndex = nodeChildIndex(nodeIndex, childIndex);
        if (childNodeIndex == kInvalidChildIndex) {
            return kMaterialAir;
        }

        nodeIndex = chunk.octreeData.x + childNodeIndex;
        nodeExtent = childExtent;
    }

    return kMaterialAir;
}

uint sampleSceneMaterial(vec3 position)
{
    if (!hasSceneChunks()) {
        return kMaterialAir;
    }

    const int extent = chunkResolution();
    const ivec3 voxelCoord = ivec3(floor(position));
    const ivec3 chunkCoord = ivec3(
        floorDivInt(voxelCoord.x, extent),
        floorDivInt(voxelCoord.y, extent),
        floorDivInt(voxelCoord.z, extent));
    const uint chunkIndexPlusOne = lookupChunkIndex(chunkCoord);
    if (chunkIndexPlusOne == 0u) {
        return kMaterialAir;
    }

    return sampleChunkMaterialAtPoint(chunks[chunkIndexPlusOne - 1u], position);
}

bool intersectAabb(
    Ray ray,
    vec3 boxMin,
    vec3 boxMax,
    out float tEnter,
    out float tExit,
    out vec3 entryNormal,
    out vec3 exitNormal)
{
    const vec3 invDirection = 1.0 / ray.direction;
    const vec3 t0 = (boxMin - ray.origin) * invDirection;
    const vec3 t1 = (boxMax - ray.origin) * invDirection;
    const vec3 tNear3 = min(t0, t1);
    const vec3 tFar3 = max(t0, t1);

    tEnter = max(max(tNear3.x, tNear3.y), tNear3.z);
    tExit = min(min(tFar3.x, tFar3.y), tFar3.z);
    if (tEnter > tExit || tExit < 0.0) {
        return false;
    }

    if (tNear3.x > tNear3.y && tNear3.x > tNear3.z) {
        entryNormal = vec3(ray.direction.x > 0.0 ? -1.0 : 1.0, 0.0, 0.0);
    } else if (tNear3.y > tNear3.z) {
        entryNormal = vec3(0.0, ray.direction.y > 0.0 ? -1.0 : 1.0, 0.0);
    } else {
        entryNormal = vec3(0.0, 0.0, ray.direction.z > 0.0 ? -1.0 : 1.0);
    }

    if (tFar3.x < tFar3.y && tFar3.x < tFar3.z) {
        exitNormal = vec3(ray.direction.x > 0.0 ? 1.0 : -1.0, 0.0, 0.0);
    } else if (tFar3.y <= tFar3.x && tFar3.y < tFar3.z) {
        exitNormal = vec3(0.0, ray.direction.y > 0.0 ? 1.0 : -1.0, 0.0);
    } else {
        exitNormal = vec3(0.0, 0.0, ray.direction.z > 0.0 ? 1.0 : -1.0);
    }

    return true;
}

bool traverseChunkOctree(Ray ray, GpuChunk chunk, float tMin, float tMax, out Hit hit)
{
    hit.found = false;
    hit.t = 1e30;
    hit.lodApproximation = false;

    if (chunk.octreeData.y == 0u) {
        return false;
    }

    const float chunkExtent = float(chunk.coordAndResolution.w);
    const vec3 chunkMin = vec3(chunk.coordAndResolution.xyz) * chunkExtent;
    const vec3 chunkMax = chunkMin + vec3(chunkExtent);

    float rootEnter = 0.0;
    float rootExit = 0.0;
    vec3 rootNormal = vec3(0.0, 1.0, 0.0);
    vec3 rootExitNormal = vec3(0.0, -1.0, 0.0);
    if (!intersectAabb(ray, chunkMin, chunkMax, rootEnter, rootExit, rootNormal, rootExitNormal)) {
        return false;
    }

    rootEnter = max(rootEnter, tMin);
    rootExit = min(rootExit, tMax);
    if (rootEnter > rootExit) {
        return false;
    }

    uint nodeStack[kMaxOctreeStackEntries];
    vec3 minStack[kMaxOctreeStackEntries];
    float extentStack[kMaxOctreeStackEntries];
    float enterStack[kMaxOctreeStackEntries];
    float exitStack[kMaxOctreeStackEntries];
    vec3 normalStack[kMaxOctreeStackEntries];
    vec3 exitNormalStack[kMaxOctreeStackEntries];
    int stackSize = 0;

    nodeStack[stackSize] = chunk.octreeData.x + chunk.octreeData.y - 1u;
    minStack[stackSize] = chunkMin;
    extentStack[stackSize] = chunkExtent;
    enterStack[stackSize] = rootEnter;
    exitStack[stackSize] = rootExit;
    normalStack[stackSize] = rootNormal;
    exitNormalStack[stackSize] = rootExitNormal;
    stackSize += 1;

    while (stackSize > 0) {
        stackSize -= 1;

        const uint nodeIndex = nodeStack[stackSize];
        const vec3 nodeMin = minStack[stackSize];
        const float nodeExtent = extentStack[stackSize];
        const float nodeEnter = enterStack[stackSize];
        const float nodeExit = exitStack[stackSize];
        const vec3 nodeNormal = normalStack[stackSize];
        const vec3 nodeExitNormal = exitNormalStack[stackSize];

        const bool isLeaf = nodeIsLeaf(nodeIndex);
        const vec3 nodeCenter = nodeMin + vec3(nodeExtent * 0.5);
        const vec3 cameraToNode = nodeCenter - pc.cameraPosition.xyz;
        const float cameraToNodeDistanceSquared = dot(cameraToNode, cameraToNode);
        const float childExtent = nodeExtent * 0.5;
        const float lodThreshold = lodFactor() * lodFactor() * cameraToNodeDistanceSquared;
        const bool stopAtCurrentNode =
            !isLeaf && lodFactor() > 0.0 && childExtent * childExtent < lodThreshold;

        if (isLeaf || stopAtCurrentNode) {
            const uint materialId = isLeaf ? nodeMaterialId(nodeIndex) : kMaterialStone;
            const bool originInsideNode =
                all(greaterThanEqual(ray.origin, nodeMin - vec3(kRayEpsilon))) &&
                all(lessThanEqual(ray.origin, nodeMin + vec3(nodeExtent) + vec3(kRayEpsilon)));
            const float surfaceT = originInsideNode ? nodeExit : nodeEnter;
            const vec3 surfaceNormal = originInsideNode ? nodeExitNormal : nodeNormal;
            hit.found = true;
            hit.t = surfaceT;
            hit.position = ray.origin + ray.direction * surfaceT;
            hit.normal = surfaceNormal;
            hit.materialId = materialId;
            hit.albedo = isLeaf
                ? materialAlbedo(materialId)
                : approximateNodeAlbedo(nodeIndex, chunk.octreeData.x);
            hit.lodApproximation = stopAtCurrentNode;
            return true;
        }

        uint childNodeIndices[8];
        vec3 childMins[8];
        float childEnters[8];
        float childExits[8];
        vec3 childNormals[8];
        vec3 childExitNormals[8];
        int childCount = 0;

        const uint childMask = nodeChildMask(nodeIndex);
        for (uint childIndex = 0u; childIndex < 8u; ++childIndex) {
            if ((childMask & (1u << childIndex)) == 0u) {
                continue;
            }

            const uint childNodeIndex = nodeChildIndex(nodeIndex, childIndex);
            if (childNodeIndex == kInvalidChildIndex) {
                continue;
            }

            const vec3 childMin = nodeMin + vec3(
                (childIndex & 1u) != 0u ? childExtent : 0.0,
                (childIndex & 2u) != 0u ? childExtent : 0.0,
                (childIndex & 4u) != 0u ? childExtent : 0.0);
            const vec3 childMax = childMin + vec3(childExtent);

            float childEnter = 0.0;
            float childExit = 0.0;
            vec3 childNormal = vec3(0.0, 1.0, 0.0);
            vec3 childExitNormal = vec3(0.0, -1.0, 0.0);
            if (!intersectAabb(
                    ray,
                    childMin,
                    childMax,
                    childEnter,
                    childExit,
                    childNormal,
                    childExitNormal)) {
                continue;
            }

            childEnter = max(childEnter, nodeEnter);
            childExit = min(childExit, nodeExit);
            if (childEnter > childExit) {
                continue;
            }

            int insertIndex = childCount;
            while (insertIndex > 0 && childEnter < childEnters[insertIndex - 1]) {
                childNodeIndices[insertIndex] = childNodeIndices[insertIndex - 1];
                childMins[insertIndex] = childMins[insertIndex - 1];
                childEnters[insertIndex] = childEnters[insertIndex - 1];
                childExits[insertIndex] = childExits[insertIndex - 1];
                childNormals[insertIndex] = childNormals[insertIndex - 1];
                childExitNormals[insertIndex] = childExitNormals[insertIndex - 1];
                insertIndex -= 1;
            }

            childNodeIndices[insertIndex] = chunk.octreeData.x + childNodeIndex;
            childMins[insertIndex] = childMin;
            childEnters[insertIndex] = childEnter;
            childExits[insertIndex] = childExit;
            childNormals[insertIndex] = childNormal;
            childExitNormals[insertIndex] = childExitNormal;
            childCount += 1;
        }

        for (int child = childCount - 1; child >= 0; --child) {
            if (stackSize >= kMaxOctreeStackEntries) {
                break;
            }

            nodeStack[stackSize] = childNodeIndices[child];
            minStack[stackSize] = childMins[child];
            extentStack[stackSize] = childExtent;
            enterStack[stackSize] = childEnters[child];
            exitStack[stackSize] = childExits[child];
            normalStack[stackSize] = childNormals[child];
            exitNormalStack[stackSize] = childExitNormals[child];
            stackSize += 1;
        }
    }

    return false;
}

bool intersectSceneBounds(Ray ray, out float tEnter, out vec3 entryNormal)
{
    const vec3 boxMin = pc.sceneMin.xyz;
    const vec3 boxMax = pc.sceneMax.xyz;
    float tExit = 0.0;
    vec3 exitNormal = vec3(0.0, -1.0, 0.0);
    return intersectAabb(ray, boxMin, boxMax, tEnter, tExit, entryNormal, exitNormal);
}

bool sceneIntersect(Ray ray, out Hit hit)
{
    hit.found = false;
    hit.t = 1e30;

    if (!hasSceneChunks()) {
        return false;
    }

    float tEnter = 0.0;
    vec3 currentNormal = vec3(0.0, 1.0, 0.0);
    if (!intersectSceneBounds(ray, tEnter, currentNormal)) {
        return false;
    }

    float currentT = max(tEnter, 0.0);
    const int chunkExtent = chunkResolution();
    const vec3 startPosition = ray.origin + ray.direction * (currentT + kRayEpsilon);
    const ivec3 startVoxelCoord = ivec3(floor(startPosition));
    ivec3 chunkCoord = ivec3(
        floorDivInt(startVoxelCoord.x, chunkExtent),
        floorDivInt(startVoxelCoord.y, chunkExtent),
        floorDivInt(startVoxelCoord.z, chunkExtent));
    const ivec3 stepDir = ivec3(sign(ray.direction));

    const vec3 chunkExtent3 = vec3(float(chunkExtent));
    const vec3 nextBoundary = vec3(
        stepDir.x > 0 ? float(chunkCoord.x + 1) * chunkExtent3.x : float(chunkCoord.x) * chunkExtent3.x,
        stepDir.y > 0 ? float(chunkCoord.y + 1) * chunkExtent3.y : float(chunkCoord.y) * chunkExtent3.y,
        stepDir.z > 0 ? float(chunkCoord.z + 1) * chunkExtent3.z : float(chunkCoord.z) * chunkExtent3.z);
    const vec3 tDelta = vec3(
        ray.direction.x == 0.0 ? 1e30 : abs(chunkExtent3.x / ray.direction.x),
        ray.direction.y == 0.0 ? 1e30 : abs(chunkExtent3.y / ray.direction.y),
        ray.direction.z == 0.0 ? 1e30 : abs(chunkExtent3.z / ray.direction.z));
    vec3 tMax = vec3(
        ray.direction.x == 0.0 ? 1e30 : (nextBoundary.x - ray.origin.x) / ray.direction.x,
        ray.direction.y == 0.0 ? 1e30 : (nextBoundary.y - ray.origin.y) / ray.direction.y,
        ray.direction.z == 0.0 ? 1e30 : (nextBoundary.z - ray.origin.z) / ray.direction.z);

    const int resolution = chunkResolution();
    const ivec3 sceneMinChunk = pc.chunkGridOrigin.xyz;
    const ivec3 sceneMaxChunk =
        sceneMinChunk + ivec3(pc.chunkGridSize.x, pc.chunkGridSize.y, pc.chunkGridSize.z);

    const int maxDdaSteps = int(max(pc.settings.w, 1u));
    for (int stepIndex = 0; stepIndex < maxDdaSteps; ++stepIndex) {
        const bool outsideScene =
            any(lessThan(chunkCoord, sceneMinChunk)) ||
            any(greaterThanEqual(chunkCoord, sceneMaxChunk));
        if (outsideScene) {
            return false;
        }

        const uint currentChunkIndexPlusOne = lookupChunkIndex(chunkCoord);
        if (currentChunkIndexPlusOne != 0u) {
            Hit chunkHit;
            const float chunkExitT = min(tMax.x, min(tMax.y, tMax.z));
            if (traverseChunkOctree(
                    ray,
                    chunks[currentChunkIndexPlusOne - 1u],
                    currentT,
                    chunkExitT,
                    chunkHit)) {
                hit = chunkHit;
                return true;
            }
        }

        // Preserve the previous tie-break behavior while avoiding control-flow branches.
        const vec3 stepMask = vec3(
            bvec3(
                tMax.x < tMax.y && tMax.x < tMax.z,
                tMax.y <= tMax.x && tMax.y < tMax.z,
                tMax.z <= tMax.x && tMax.z <= tMax.y));
        currentT = dot(tMax, stepMask);
        tMax += stepMask * tDelta;
        chunkCoord += ivec3(stepMask) * stepDir;
        currentNormal = -vec3(stepDir) * stepMask;
    }

    return false;
}

bool traceWaterMedium(Ray ray, float maxDistance, out Hit hit, out uint transmittedMaterial)
{
    hit.found = false;
    hit.t = maxDistance;
    hit.lodApproximation = false;
    transmittedMaterial = kMaterialAir;

    if (!hasSceneChunks()) {
        return false;
    }

    const vec3 startPosition = ray.origin + ray.direction * (kRayEpsilon * 2.0);
    if (!isWaterMaterial(sampleSceneMaterial(startPosition))) {
        return false;
    }

    ivec3 voxelCoord = ivec3(floor(startPosition));
    const ivec3 stepDir = ivec3(sign(ray.direction));
    const vec3 nextBoundary = vec3(
        stepDir.x > 0 ? float(voxelCoord.x + 1) : float(voxelCoord.x),
        stepDir.y > 0 ? float(voxelCoord.y + 1) : float(voxelCoord.y),
        stepDir.z > 0 ? float(voxelCoord.z + 1) : float(voxelCoord.z));
    const vec3 tDelta = vec3(
        ray.direction.x == 0.0 ? 1e30 : abs(1.0 / ray.direction.x),
        ray.direction.y == 0.0 ? 1e30 : abs(1.0 / ray.direction.y),
        ray.direction.z == 0.0 ? 1e30 : abs(1.0 / ray.direction.z));
    vec3 tMax = vec3(
        ray.direction.x == 0.0 ? 1e30 : (nextBoundary.x - ray.origin.x) / ray.direction.x,
        ray.direction.y == 0.0 ? 1e30 : (nextBoundary.y - ray.origin.y) / ray.direction.y,
        ray.direction.z == 0.0 ? 1e30 : (nextBoundary.z - ray.origin.z) / ray.direction.z);

    const int maxMediumSteps = int(max(pc.settings.w, 1u)) * max(chunkResolution(), 1);
    for (int stepIndex = 0; stepIndex < maxMediumSteps; ++stepIndex) {
        const vec3 stepMask = vec3(
            bvec3(
                tMax.x < tMax.y && tMax.x < tMax.z,
                tMax.y <= tMax.x && tMax.y < tMax.z,
                tMax.z <= tMax.x && tMax.z <= tMax.y));
        const float boundaryT = dot(tMax, stepMask);
        if (boundaryT > maxDistance - kRayEpsilon * 2.0) {
            return false;
        }

        const vec3 boundaryNormal = -vec3(stepDir) * stepMask;
        voxelCoord += ivec3(stepMask) * stepDir;
        tMax += stepMask * tDelta;

        const vec3 samplePosition = ray.origin + ray.direction * (boundaryT + kRayEpsilon * 2.0);
        transmittedMaterial = sampleSceneMaterial(samplePosition);
        if (isWaterMaterial(transmittedMaterial)) {
            continue;
        }

        hit.found = true;
        hit.t = boundaryT;
        hit.position = ray.origin + ray.direction * boundaryT;
        hit.normal = boundaryNormal;
        hit.materialId = transmittedMaterial;
        hit.albedo = materialAlbedo(transmittedMaterial);
        hit.lodApproximation = false;
        return true;
    }

    return false;
}

vec3 evaluateVisibilityTransmittance(vec3 origin, vec3 direction, float maxDistance)
{
    Ray visibilityRay;
    visibilityRay.origin = origin;
    visibilityRay.direction = direction;

    vec3 transmittance = vec3(1.0);
    float remainingDistance = maxDistance;
    uint currentMediumMaterial =
        sampleSceneMaterial(visibilityRay.origin + visibilityRay.direction * (kRayEpsilon * 2.0));
    const int maxVisibilitySteps = int(max(pc.settings.w, 1u));

    for (int stepIndex = 0; stepIndex < maxVisibilitySteps; ++stepIndex) {
        Hit visibilityHit;
        uint transmittedMaterial = kMaterialAir;
        const bool insideWater = isWaterMaterial(currentMediumMaterial);
        const bool hasHit = insideWater
            ? traceWaterMedium(visibilityRay, remainingDistance, visibilityHit, transmittedMaterial)
            : sceneIntersect(visibilityRay, visibilityHit);
        const float segmentDistance = hasHit
            ? min(visibilityHit.t, remainingDistance)
            : remainingDistance;

        if (insideWater) {
            transmittance *= waterVolumeTransmittance(segmentDistance);
            if (max(transmittance.r, max(transmittance.g, transmittance.b)) < 0.001) {
                return vec3(0.0);
            }
        }

        if (!hasHit || visibilityHit.t >= remainingDistance - kRayEpsilon * 2.0) {
            return transmittance;
        }

        const uint incidentMaterial = currentMediumMaterial;
        transmittedMaterial = insideWater
            ? transmittedMaterial
            : transmittedMaterialAtInterface(visibilityHit, visibilityRay.direction);
        if (incidentMaterial == transmittedMaterial) {
            const float advance = visibilityHit.t + kRayEpsilon * 2.0;
            remainingDistance -= advance;
            visibilityRay.origin = visibilityHit.position + interfaceTransmissionOffset(visibilityHit, visibilityRay.direction);
            currentMediumMaterial = incidentMaterial;
            continue;
        }

        const bool waterInterface =
            (incidentMaterial == kMaterialWater || transmittedMaterial == kMaterialWater) &&
            (incidentMaterial == kMaterialAir || transmittedMaterial == kMaterialAir);
        if (waterInterface) {
            const float advance = visibilityHit.t + kRayEpsilon * 2.0;
            remainingDistance -= advance;
            visibilityRay.origin = visibilityHit.position + interfaceTransmissionOffset(visibilityHit, visibilityRay.direction);
            currentMediumMaterial = transmittedMaterial;
            continue;
        }

        return vec3(0.0);
    }

    return vec3(0.0);
}

bool intersectAreaLight(vec3 origin, vec3 direction, GpuAreaLight light, out float tHit)
{
    tHit = 0.0;
    const vec3 rightExtent = light.rightExtentAndDoubleSided.xyz;
    const vec3 upExtent = light.upExtent.xyz;
    const vec3 normalUnscaled = cross(rightExtent, upExtent);
    const float normalLen = length(normalUnscaled);
    if (normalLen <= 0.0) {
        return false;
    }
    const vec3 normal = normalUnscaled / normalLen;

    const float denom = dot(normal, direction);
    if (abs(denom) < 1e-7) {
        return false;
    }

    const bool doubleSided = light.rightExtentAndDoubleSided.w >= 0.5;
    if (!doubleSided && denom >= 0.0) {
        return false;
    }

    const vec3 toCenter = light.centerAndIntensity.xyz - origin;
    const float t = dot(toCenter, normal) / denom;
    if (t <= kRayEpsilon) {
        return false;
    }

    const vec3 hitPoint = origin + direction * t;
    const vec3 toHit = hitPoint - light.centerAndIntensity.xyz;
    const float r2 = dot(rightExtent, rightExtent);
    const float u2 = dot(upExtent, upExtent);
    if (r2 < 1e-12 || u2 < 1e-12) {
        return false;
    }

    const float dotR = dot(toHit, rightExtent) / r2;
    const float dotU = dot(toHit, upExtent) / u2;
    if (abs(dotR) > 1.0 || abs(dotU) > 1.0) {
        return false;
    }

    tHit = t;
    return true;
}

vec3 evaluateSunLight(Hit hit, uint incidentMaterial, vec3 waterEntrySurfaceNormal)
{
    const bool underwater = isWaterMaterial(incidentMaterial);
    const vec3 lightDirection = underwater
        ? underwaterSunDirection(waterEntrySurfaceNormal)
        : sunDirection();
    const float ndotl = max(dot(hit.normal, lightDirection), 0.0);
    if (ndotl <= 0.0 || sunIntensity() <= 0.0) {
        return vec3(0.0);
    }

    const vec3 lightTransmittance = evaluateVisibilityTransmittance(
        hit.position + hit.normal * kRayEpsilon,
        lightDirection,
        1e30);
    if (max(lightTransmittance.r, max(lightTransmittance.g, lightTransmittance.b)) <= 0.0) {
        return vec3(0.0);
    }

    vec3 transmittance = vec3(1.0);
    if (atmosphereEnabled()) {
        vec3 origin = hit.position + hit.normal * kRayEpsilon;
        if (sunOccludedByPlanet(origin)) {
            return vec3(0.0);
        }

        transmittance = computeAtmosphereExtinction(
            calculateAtmosphereOpticalDepth(origin, sunDirection()));
    }

    const float waterLighting = underwater
        ? waterUnderwaterLightBoost() * waterCausticApproximation(hit.position, waterEntrySurfaceNormal, lightDirection)
        : 1.0;

    return sunColor() * sunIntensity() * transmittance * lightTransmittance * ndotl * waterLighting;
}

vec3 evaluatePointLight(Hit hit, GpuPointLight light)
{
    const vec3 toLight = light.positionAndRange.xyz - hit.position;
    const float distanceSquared = dot(toLight, toLight);
    if (distanceSquared <= 1e-4) {
        return vec3(0.0);
    }

    const float distanceToLight = sqrt(distanceSquared);
    const float lightRange = light.positionAndRange.w;
    if (distanceToLight >= lightRange) {
        return vec3(0.0);
    }

    const vec3 lightDirection = toLight / distanceToLight;
    const float ndotl = max(dot(hit.normal, lightDirection), 0.0);
    if (ndotl <= 0.0) {
        return vec3(0.0);
    }

    const float rangeFade = pow(clamp(1.0 - distanceToLight / max(lightRange, 0.001), 0.0, 1.0), 2.0);
    if (rangeFade <= 0.0) {
        return vec3(0.0);
    }

    const vec3 lightTransmittance = evaluateVisibilityTransmittance(
        hit.position + hit.normal * kRayEpsilon,
        lightDirection,
        distanceToLight);
    if (max(lightTransmittance.r, max(lightTransmittance.g, lightTransmittance.b)) <= 0.0) {
        return vec3(0.0);
    }

    return
        light.colorAndIntensity.xyz * light.colorAndIntensity.w * lightTransmittance * rangeFade * ndotl /
        max(distanceSquared, 1.0);
}

// Area-light NEE with multiple importance sampling (power heuristic).
// Returns the full estimator value: brdf * emission * cos_surf / pdf_light * misWeight,
// where pdf_light is the solid-angle pdf of the full light strategy (uniform light
// selection times uniform area sampling). The caller does NOT multiply by areaCount.
vec3 evaluateAreaLightMIS(
    Hit hit,
    GpuAreaLight light,
    uint areaCount,
    vec3 brdf,
    inout uint rngState)
{
    const float sampleU = randomFloat(rngState) * 2.0 - 1.0;
    const float sampleV = randomFloat(rngState) * 2.0 - 1.0;
    const vec3 rightExtent = light.rightExtentAndDoubleSided.xyz;
    const vec3 upExtent = light.upExtent.xyz;
    const vec3 lightSample =
        light.centerAndIntensity.xyz +
        rightExtent * sampleU +
        upExtent * sampleV;
    const vec3 toLight = lightSample - hit.position;
    const float distanceSquared = dot(toLight, toLight);
    if (distanceSquared <= 1e-4) {
        return vec3(0.0);
    }

    const float distanceToLight = sqrt(distanceSquared);
    const vec3 lightDirection = toLight / distanceToLight;
    const float surfaceCosine = max(dot(hit.normal, lightDirection), 0.0);
    if (surfaceCosine <= 0.0) {
        return vec3(0.0);
    }

    const vec3 lightNormal = normalize(cross(rightExtent, upExtent));
    float lightCosine = dot(lightNormal, -lightDirection);
    if (light.rightExtentAndDoubleSided.w >= 0.5) {
        lightCosine = abs(lightCosine);
    }
    if (lightCosine <= 0.0) {
        return vec3(0.0);
    }

    const vec3 lightTransmittance = evaluateVisibilityTransmittance(
        hit.position + hit.normal * kRayEpsilon,
        lightDirection,
        distanceToLight);
    if (max(lightTransmittance.r, max(lightTransmittance.g, lightTransmittance.b)) <= 0.0) {
        return vec3(0.0);
    }

    const float lightArea = 4.0 * length(cross(rightExtent, upExtent));

    // Solid-angle pdfs for both sampling strategies.
    const float pdfLight = distanceSquared / (lightArea * lightCosine * float(areaCount));
    const float pdfBrdf = surfaceCosine * kInvPi;
    const float misWeight = powerHeuristic(pdfLight, pdfBrdf);

    const vec3 emission = light.color.xyz * light.centerAndIntensity.w;
    // brdf * emission * cosSurf / pdfLight = brdf * emission * cosSurf * areaCount * lightArea * cosLight / d^2
    return
        brdf * emission * lightTransmittance * surfaceCosine * float(areaCount) * lightArea *
        lightCosine * misWeight / distanceSquared;
}

struct AreaLightHit {
    float t;
    vec3 contribution;
    vec3 normal;
    bool found;
};

// Intersects the ray against all area lights. If the closest hit is within maxT,
// returns the MIS-weighted emission contribution for the BRDF sampling strategy.
// `useMIS` should be false when there is no preceding BRDF sample (e.g. primary ray).
AreaLightHit traceAreaLights(
    vec3 origin,
    vec3 direction,
    float maxT,
    float pdfBrdf,
    bool useMIS)
{
    AreaLightHit result;
    result.t = maxT;
    result.contribution = vec3(0.0);
    result.normal = vec3(0.0);
    result.found = false;

    const uint count = min(lights.counts.y, 8u);
    int bestIdx = -1;
    for (uint i = 0u; i < count; ++i) {
        float t;
        if (intersectAreaLight(origin, direction, lights.areaLights[i], t) && t < result.t) {
            result.t = t;
            bestIdx = int(i);
        }
    }

    if (bestIdx < 0) {
        return result;
    }

    const GpuAreaLight light = lights.areaLights[bestIdx];
    const vec3 rightExtent = light.rightExtentAndDoubleSided.xyz;
    const vec3 upExtent = light.upExtent.xyz;
    const vec3 lightNormal = normalize(cross(rightExtent, upExtent));
    const bool doubleSided = light.rightExtentAndDoubleSided.w >= 0.5;
    float lightCosine = dot(lightNormal, -direction);
    if (doubleSided) {
        lightCosine = abs(lightCosine);
    }
    if (lightCosine <= 0.0) {
        return result;
    }

    const float distanceSquared = result.t * result.t;
    const float lightArea = 4.0 * length(cross(rightExtent, upExtent));
    const float pdfLight = distanceSquared / (lightArea * lightCosine * float(count));
    const float misWeight = useMIS ? powerHeuristic(pdfBrdf, pdfLight) : 1.0;

    const vec3 emission = light.color.xyz * light.centerAndIntensity.w;
    result.contribution = emission * misWeight;
    result.normal = (dot(lightNormal, direction) < 0.0) ? lightNormal : -lightNormal;
    result.found = true;
    return result;
}

vec3 evaluateDirectLighting(Hit hit, uint incidentMaterial, vec3 waterEntrySurfaceNormal, inout uint rngState)
{
    const vec3 brdf = materialDiffuseBrdf(hit);
    // Sun and point lights are delta lights: BRDF sampling cannot generate these
    // directions, so the MIS weight collapses to 1 and we use NEE alone.
    vec3 directLighting = brdf * evaluateSunLight(hit, incidentMaterial, waterEntrySurfaceNormal);

    const uint pointLightCount = min(lights.counts.x, 8u);
    if (pointLightCount > 0u) {
        const uint lightIndex = min(uint(randomFloat(rngState) * float(pointLightCount)), pointLightCount - 1u);
        directLighting +=
            brdf * evaluatePointLight(hit, lights.pointLights[lightIndex]) * float(pointLightCount);
    }

    const uint areaLightCount = min(lights.counts.y, 8u);
    if (areaLightCount > 0u) {
        const uint lightIndex = min(uint(randomFloat(rngState) * float(areaLightCount)), areaLightCount - 1u);
        directLighting +=
            evaluateAreaLightMIS(hit, lights.areaLights[lightIndex], areaLightCount, brdf, rngState);
    }

    return directLighting;
}

vec3 tracePath(Ray ray, inout uint rngState, out vec4 primaryGuide)
{
    vec3 radiance = vec3(0.0);
    vec3 throughput = vec3(1.0);
    bool primaryGuideWritten = false;
    uint currentMediumMaterial = sampleSceneMaterial(ray.origin + ray.direction * (kRayEpsilon * 2.0));
    const uint maxSurfaceBounces = max(pc.settings.z, 1u);
    const uint maxWaterInterfaceEvents = waterMaxInterfaceEvents();
    uint surfaceBounce = 0u;
    uint waterInterfaceEvents = isWaterMaterial(currentMediumMaterial) ? 1u : 0u;
    vec3 waterEntrySurfaceNormal = kWorldUp;
    float prevPdfBrdf = 0.0;
    bool prevSampledBrdf = false;

    while (surfaceBounce < maxSurfaceBounces) {
        Hit hit;
        const bool insideWater = isWaterMaterial(currentMediumMaterial);
        uint transmittedMaterial = kMaterialAir;
        const bool hasHit = insideWater
            ? traceWaterMedium(ray, kFarDistance, hit, transmittedMaterial)
            : sceneIntersect(ray, hit);
        const float sceneT = hasHit ? hit.t : kFarDistance;

        // BRDF sampling strategy contribution: detect rays that hit an area light
        // before the next scene surface and add the MIS-weighted emission.
        const AreaLightHit lightHit = traceAreaLights(
            ray.origin,
            ray.direction,
            sceneT,
            prevPdfBrdf,
            prevSampledBrdf);
        const bool hitLight = lightHit.found;
        const float segmentEnd = hitLight ? lightHit.t : sceneT;

        if (!primaryGuideWritten) {
            if (hasHit) {
                primaryGuide = vec4(hit.normal * 0.5 + 0.5, hit.t);
            } else if (hitLight) {
                primaryGuide = vec4(lightHit.normal * 0.5 + 0.5, lightHit.t);
            } else {
                primaryGuide = vec4(normalize(ray.direction) * 0.5 + 0.5, 0.0);
            }
            primaryGuideWritten = true;
        }

        const bool marchViewAtmosphere =
            atmosphereEnabled() && !insideWater && (surfaceBounce == 0u || (!hasHit && !hitLight));
        vec3 segmentTransmittance = vec3(1.0);
        if (marchViewAtmosphere) {
            radiance += throughput * marchAtmosphereScattering(
                ray.origin,
                ray.direction,
                (hasHit || hitLight) ? segmentEnd : kFarDistance,
                sunColor() * sunIntensity(),
                segmentTransmittance);
            throughput *= segmentTransmittance;
        }

        if (insideWater) {
            throughput *= waterVolumeTransmittance(segmentEnd);
            if (max(throughput.r, max(throughput.g, throughput.b)) < 0.02) {
                break;
            }
        }

        if (hitLight) {
            radiance += throughput * lightHit.contribution;
            break;
        }

        if (!hasHit) {
            if (atmosphereEnabled()) {
                radiance += throughput * renderAtmosphereSunDisc(ray.direction, segmentTransmittance);
            } else {
                radiance += throughput * skyBaseColor(ray.direction);
                if (surfaceBounce == 0u) {
                    radiance += throughput * sunDiscColor(ray.direction);
                }
            }
            break;
        }

        const uint incidentMaterial = currentMediumMaterial;
        transmittedMaterial = insideWater
            ? transmittedMaterial
            : transmittedMaterialAtInterface(hit, ray.direction);
        if (incidentMaterial == transmittedMaterial) {
            currentMediumMaterial = incidentMaterial;
            ray.origin = hit.position + interfaceTransmissionOffset(hit, ray.direction);
            prevPdfBrdf = 0.0;
            prevSampledBrdf = false;
            continue;
        }

        const bool isWaterHit = isWaterMaterial(hit.materialId);
        const float directLightingProbability = directLightingSampleProbability(surfaceBounce);
        if (!isWaterHit && randomFloat(rngState) <= directLightingProbability) {
            radiance +=
                throughput *
                evaluateDirectLighting(hit, incidentMaterial, waterEntrySurfaceNormal, rngState) /
                directLightingProbability;
        }

        const bool waterInterface =
            (incidentMaterial == kMaterialWater || transmittedMaterial == kMaterialWater) &&
            (incidentMaterial == kMaterialAir || transmittedMaterial == kMaterialAir);
        if (waterInterface) {
            if (waterInterfaceEvents >= maxWaterInterfaceEvents) {
                currentMediumMaterial = transmittedMaterial;
                ray.origin = hit.position + interfaceTransmissionOffset(hit, ray.direction);
                prevPdfBrdf = 0.0;
                prevSampledBrdf = false;
                continue;
            }

            const vec3 surfaceNormal = waterSurfaceNormal(hit.normal, ray.direction);
            const float waterIor = waterRefractiveIndex();
            const float etaIncident = incidentMaterial == kMaterialWater ? waterIor : 1.0;
            const float etaTransmitted = transmittedMaterial == kMaterialWater ? waterIor : 1.0;
            const float eta = etaIncident / etaTransmitted;
            const float cosTheta = max(dot(-ray.direction, surfaceNormal), 0.0);
            const float fresnel = dielectricFresnel(cosTheta, etaIncident, etaTransmitted);
            const vec3 reflectedDirection = reflect(ray.direction, surfaceNormal);
            const vec3 refractedDirection = refract(ray.direction, surfaceNormal, eta);
            const bool canRefract = dot(refractedDirection, refractedDirection) > 0.0;
            radiance +=
                throughput * waterSpecularThroughput(hit.albedo) * fresnel * environmentRadiance(reflectedDirection);

            if (!canRefract) {
                const vec3 newDir = sampleGlossyReflection(
                    reflectedDirection,
                    surfaceNormal,
                    waterSurfaceRoughness(),
                    rngState);
                throughput *= waterSpecularThroughput(hit.albedo);
                if (max(throughput.r, max(throughput.g, throughput.b)) < 0.02) {
                    break;
                }

                ray.origin = hit.position + surfaceNormal * kRayEpsilon;
                ray.direction = newDir;
                currentMediumMaterial = incidentMaterial;
                prevPdfBrdf = 0.0;
                prevSampledBrdf = false;
                continue;
            }

            throughput *= waterTransmissionThroughput(hit.albedo) * (1.0 - fresnel);
            if (max(throughput.r, max(throughput.g, throughput.b)) < 0.02) {
                break;
            }

            ray.origin = hit.position + interfaceTransmissionOffset(hit, ray.direction);
            ray.direction = normalize(refractedDirection);
            currentMediumMaterial = transmittedMaterial;
            waterInterfaceEvents += 1u;
            if (transmittedMaterial == kMaterialWater) {
                waterEntrySurfaceNormal = surfaceNormal;
            }
            prevPdfBrdf = 0.0;
            prevSampledBrdf = false;
            continue;
        }

        surfaceBounce += 1u;
        currentMediumMaterial = incidentMaterial;
        ray.origin = hit.position + hit.normal * kRayEpsilon;
        throughput *= hit.albedo;
        if (max(throughput.r, max(throughput.g, throughput.b)) < 0.02) {
            break;
        }

        const vec3 newDir = sampleCosineHemisphere(hit.normal, rngState);
        ray.direction = newDir;
        prevPdfBrdf = max(dot(hit.normal, newDir), 0.0) * kInvPi;
        prevSampledBrdf = true;
    }

    return radiance;
}

float luminance(vec3 color)
{
    return dot(color, vec3(0.2126, 0.7152, 0.0722));
}

void main()
{
    const vec2 pixel = gl_FragCoord.xy;
    uint rngState =
        uint(pixel.x) * 1973u ^
        uint(pixel.y) * 9277u ^
        (pc.settings.x + 1u) * 26699u;

    const vec3 forward = normalize(pc.cameraForward.xyz);
    const vec3 worldUp = abs(forward.y) > 0.999 ? vec3(0.0, 0.0, 1.0) : kWorldUp;
    const vec3 right = normalize(cross(forward, worldUp));
    const vec3 up = normalize(cross(right, forward));
    const float aspectRatio = max(pc.frameData.w, 0.01);
    const float tanHalfFov = tan(radians(max(pc.frameData.z, 1.0)) * 0.5);

    vec3 color = vec3(0.0);
    float luminanceSum = 0.0;
    float luminanceSquaredSum = 0.0;
    const uint sampleCount = max(pc.settings.y, 1u);
    for (uint sampleIndex = 0u; sampleIndex < sampleCount; ++sampleIndex) {
        const vec2 jitter = sampleIndex == 0u
            ? vec2(0.0)
            : vec2(randomFloat(rngState), randomFloat(rngState));
        vec2 ndc = ((pixel + jitter) / pc.frameData.xy) * 2.0 - 1.0;
        ndc.x *= aspectRatio;
        ndc.y = -ndc.y;

        Ray ray;
        ray.origin = pc.cameraPosition.xyz;
        ray.direction = normalize(
            forward +
            right * (ndc.x * tanHalfFov) +
            up * (ndc.y * tanHalfFov));

        vec4 sampleGuide = vec4(0.0);
        const vec3 sampleRadiance = tracePath(ray, rngState, sampleGuide);
        if (sampleIndex == 0u) {
            outGuide = sampleGuide;
        }

        color += sampleRadiance;

        const float sampleLuminance = luminance(sampleRadiance);
        luminanceSum += sampleLuminance;
        luminanceSquaredSum += sampleLuminance * sampleLuminance;
    }

    color /= float(sampleCount);
    const float meanLuminance = luminanceSum / float(sampleCount);
    const float variance = max(
        luminanceSquaredSum / float(sampleCount) - meanLuminance * meanLuminance,
        0.0);
    outColor = vec4(color, variance);
}