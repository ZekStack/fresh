#pragma once

#include "FreshFlashStorage.h"

class FreshLittleFSStorage final : public FreshFlashStorage {
  public:
	explicit FreshLittleFSStorage(
	    const FreshLittleFSConfig &config = FreshLittleFSConfig()
	);
	const char *name() const override;

  private:
	FreshResult mount() override;
	FreshResult unmount() override;
	FreshTaskStackRequirement syncTaskStackRequirement() const override {
		return FreshTaskStackRequirement::Internal;
	}

	FreshLittleFSConfig _config;
};

using FreshInternalFlashStorage = FreshLittleFSStorage;
