terraform {
  required_version = ">= 1.6"
  required_providers {
    azurerm = { source = "hashicorp/azurerm", version = "~> 4.0" }
    random  = { source = "hashicorp/random", version = "~> 3.6" }
  }
}

provider "azurerm" {
  features {}
  # Student subscriptions cannot register every provider; the ones used here are registered already.
  resource_provider_registrations = "none"
  subscription_id                 = var.subscription_id
}
