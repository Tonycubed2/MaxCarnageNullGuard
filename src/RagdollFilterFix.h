#pragma once

// MaxCarnageNullGuard 1.1: fix for Maximum Carnage's limb-detach code, which made gored corpses twitch forever.
namespace RagdollFilterFix
{
	// Find and patch Carnage's raw collision-filter writes. Call once at kPostLoad, after the module is loaded.
	// a_canCommit: false when the Address Library could not be loaded - the filter is still fixed, but the change
	// is not re-committed to the physics world (same as v1.1 already did on Skyrim SE).
	void Install(bool a_canCommit);
}
